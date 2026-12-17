#ifndef VSYNC_LOCK_H
#define VSYNC_LOCK_H

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <vector>

// --vsync-lock: paced page flips, and the display phase locked to the video.
//
// The display thread commits once per refresh, lead_us() before the vblank
// (the OSD goes in the same commit, so it never takes a vblank from the
// video). Which frame: with capture timestamps (the timing SEI), each frame
// belongs to the vblank at its capture time + target latency (due_us()), so
// one that comes in early waits for its own vblank and only one that misses
// it is dropped -- the link delivers in bursts, a frame can come in before
// the one ahead of it has gone out. Without them, the newest frame.
//
// When the video rate is the refresh rate or an integer fraction of it, the
// refresh rate is trimmed by up to +-1000 ppm through a kernel knob (VOP2's
// debugfs vsync_adjust in ppm, or the Artosyn VO's pixel clock, sysfs
// pclk_hz), which puts the vblanks on the frames' due
// times: each frame then goes out after a constant latency, chosen so that
// all but the latest 1% are ready guard_us before their commit deadline.
// The camera and the display run off different clocks, so without the lock
// the frames drift through the refresh and, whenever they sit near the
// commit deadline, the link's jitter decides which vblank each one makes:
// repeated and dropped frames, seen as judder on fast pans.
//
// The trim is the camera's rate against the display's (feed-forward, from
// the capture timestamps) plus a PI loop on the phase of the due times (of
// the median frame, without capture timestamps). The target latency is the
// median plus a high quantile of the deviations from it (spread_quantile,
// --vsync-lock-quantile) over the last spread_window_s (--vsync-lock-window),
// at most max_margin_ms (--vsync-lock-max-margin): the frames later than
// that come in after their vblank and are dropped. The smoothness levels
// (--vsync-lock-smoothness, the menu's GS -> System -> Display -> Smoothness)
// set the quantile and the limit together: 2 = 0.99 / 12 ms drops ~0.6 % on
// the bench, 4 (default) = 0.998 / 16 ms ~0.25 % for ~4 ms more latency. The
// late frames that remain are rare outliers, which a short window mostly
// doesn't hold: 0.9999 over 60 s with a 25 ms cap kept ~1 drop a minute for
// ~9 ms more, but after a link outage it held the latency up to 19 ms higher
// for over a minute -- hence the 10 s default window. Levels 6 and 7 add a
// fixed extra_ms on top instead (half a frame, one frame at 60 fps): it
// catches those outliers without having seen them, and since it doesn't move
// with the window it costs the lock nothing (see vsync_lock.cpp).
//
// The target rises at once and falls slowly (by the trim's pace), except when
// it is whole refreshes too high -- a link queue that built up and drained --
// or the frames would wait longer than the decoder's spare buffers last: then
// it drops by whole refreshes at once, which keeps the phase (vsync_lock.cpp).
//
// Where the display path can't take a step in the refresh rate, the trim
// moves at most slew_ppm per refresh (--vsync-lock-slew). The P1 HD VRX's
// HDMI (LT9611EX, MIPI DSI to HDMI) follows the trim, an offset held is
// fine, but on the bench sink (an HDMI capture stick) a step of 20 ppm
// already shifts the picture sideways for a moment and 400 ppm (a step the
// lock took every 0.5 s) loses it altogether; 1 ppm per refresh is clean.
// The controller then aims at the phase no faster than that slew can stop
// it (vsync_lock.cpp).
//
// The capture timestamps come mapped onto this clock by the receiver's
// clock sync, and that mapping steps whenever the sync moves to another
// probe: by a millisecond or so on the bench, more over the AR8030 in
// flight, where the round trip swings. Every step would move all due times
// at once (dropped or repeated frames) and kick the phase off by as much.
// The camera ticks perfectly regularly, so the lock takes the steps out
// (stable_capture()) and works on a step-free capture time.
class VsyncLock {
public:
	// period_us: the display mode's nominal refresh period, clock_khz: its
	// pixel clock. guard_us: how long before the commit deadline the late
	// frames should be ready. spread_quantile, spread_window_s,
	// max_margin_ms: the share of the frames the target latency waits for,
	// over how long, and its limit; extra_ms: a fixed wait on top (see above).
	// slew_ppm: most the trim moves per refresh, 0: no limit.
	void init(int drm_fd, uint32_t crtc_index, double period_us, uint32_t clock_khz, unsigned guard_us,
	          double spread_quantile = 0.998, double spread_window_s = 10, double max_margin_ms = 16,
	          double extra_ms = 0, double slew_ppm = 0);
	// Any thread, any time: a new quantile, margin limit and extra wait (the menu).
	void set_spread(double spread_quantile, double max_margin_ms, double extra_ms);
	// Smoothness level -> quantile, margin limit and extra wait, 0 (least
	// latency, most drops) .. kSmoothnessLevels - 1; out-of-range levels are
	// clamped.
	static const int kSmoothnessLevels = 8;
	static const int kDefaultSmoothness = 4;
	static void smoothness(int level, double *spread_quantile, double *max_margin_ms, double *extra_ms);
	// Back to the nominal refresh rate.
	void shutdown();
	// The same from a signal handler: async-signal-safe.
	void reset_from_signal();

	// Frame thread: a decoded frame was handed to the display at t_us;
	// capture_us is its capture time on this clock, 0 if unknown. Returns
	// the capture time with the clock mapping's steps taken out, for
	// due_us() (0 if unknown). rx_done_us, fed_us and bytes only go to the
	// dump (0 if unknown).
	uint64_t frame_ready(uint64_t t_us, uint64_t capture_us, uint64_t rx_done_us = 0,
	                     uint64_t fed_us = 0, uint32_t bytes = 0);
	// Frame thread: the display never showed a frame (a newer one replaced it
	// before its commit).
	void frame_dropped();

	// Display thread, from here on.
	// When to commit for the next vblank that can still be made after now_us,
	// that vblank's sequence number and time.
	uint64_t next_deadline(uint64_t now_us, uint32_t *target_seq, uint64_t *vblank_us) const;
	// The vblank time a frame captured at capture_us belongs to (to within
	// half a refresh), 0: no capture-time scheduling, show the newest frame.
	uint64_t due_us(uint64_t capture_us) const {
		return slot_mode_ && !holding_ && capture_us ? (uint64_t)((int64_t)capture_us + (int64_t)target_lat_us_) : 0;
	}
	// A vblank was seen (page flip event or vblank wait).
	void vblank(uint32_t seq, uint64_t t_us);
	// A commit aimed at target_seq went out at landed_seq. woke_us and
	// commit_us: how long after the deadline the thread woke and committed.
	void commit_landed(uint32_t target_seq, uint32_t landed_seq, uint64_t woke_us, uint64_t commit_us);
	// Waits for the next vblank when there is nothing to commit, so the
	// vblank timeline stays fresh. false: no vblank (CRTC off).
	bool wait_vblank();
	// Once per refresh: moves the trim (slew_ppm), and every kTickUs runs
	// the controller and publishes the facts.
	void tick(uint64_t now_us);

	double period_us() const { return period_us_; }
	unsigned lead_us() const { return lead_us_; }

	// --vsync-lock-dump: every frame, vblank and controller tick as a line
	// of text, to work the controller out from a flight. The path goes
	// through strftime, so each run gets its own file. Lines (times in us):
	//   F <ready> <capture as mapped> <capture, steps taken out> <frame
	//     complete in rx> <fed to the decoder> <access unit bytes>
	//   V <vblank seq> <vblank> <capture of the frame it showed, 0: repeat>
	//   T <now> <target latency> <ppm> <phase error> <margin> <lead> <feed-forward ppm>
	void open_dump(const char *path_template);
	// Display thread: the vblank showed the frame captured at capture_us
	// (frame_ready()'s; 0 if no new frame went out).
	void dump_vblank(uint32_t seq, uint64_t vblank_us, uint64_t capture_us);

private:
	struct Sample {
		uint64_t t_us;        // frame ready
		uint64_t capture_us;  // 0: unknown
		double phase_us;      // since the vblank before it, in [0, period)
	};
	static const int kSamples = 256;
	static const uint64_t kTickUs = 500000;
	static const uint64_t kWindowUs = 2000000;
	static const int kRateTicks = 20;  // drops and misses per second over ~10 s

	void set_ppm(double ppm);
	void slew();
	bool write_knob(double ppm);
	bool read_knob(double *ppm);
	void update_margin();
	uint64_t stable_capture(uint64_t capture_us, uint64_t t_us);
	bool vblank_known() const { return last_vbl_us_ != 0; }

	int drm_fd_ = -1;
	uint32_t crtc_index_ = 0;
	int knob_fd_ = -1;
	uint64_t knob_nominal_hz_ = 0;  // pclk_hz: the mode's pixel clock; 0: vsync_adjust
	char knob_reset_[24] = "";      // what puts the knob back on nominal
	int knob_reset_len_ = 0;
	double nominal_period_us_ = 0;
	unsigned guard_us_ = 0;
	// Read by tick() on the display thread, set from the menu: atomic.
	std::atomic<double> spread_quantile_{0.998};
	std::atomic<double> max_margin_us_{16000};
	std::atomic<double> extra_us_{0};

	// Vblank timeline: written by the display thread under mutex_, read
	// under it by the frame thread.
	mutable std::mutex mutex_;
	uint32_t last_seq_ = 0;
	uint64_t last_vbl_us_ = 0;
	double period_us_ = 0;
	uint32_t ref_seq_ = 0;
	uint64_t ref_us_ = 0;

	// Frame ready samples (ring), under mutex_.
	Sample samples_[kSamples];
	int sample_next_ = 0;
	int sample_count_ = 0;
	unsigned drops_ = 0;

	// Clock mapping steps taken out of the capture times, under mutex_.
	static const int kIntervals = 15;
	uint64_t last_capture_us_ = 0;
	double intervals_[kIntervals];  // the last capture intervals (ring)
	int interval_next_ = 0;
	int interval_count_ = 0;
	int64_t capture_corr_us_ = 0;   // added to the mapped capture times
	uint64_t last_step_us_ = 0;
	unsigned steps_ = 0;
	double largest_step_us_ = 0;
	uint64_t last_bad_capture_log_us_ = 0;

	// Each frame's phase against its window's median (ring, spread_window_s
	// at one frame per refresh), for the margin.
	std::vector<double> deviations_ = std::vector<double>(600);
	int deviation_next_ = 0;
	int deviation_count_ = 0;

	// Commit lead, adapted to missed commits.
	unsigned lead_us_ = 2000;
	uint64_t last_miss_us_ = 0;
	uint64_t last_lead_step_us_ = 0;
	uint64_t last_lead_relax_us_ = 0;
	unsigned misses_ = 0;

	// The last kRateTicks ticks' drops and misses, for their rates.
	struct TickCounts {
		unsigned drops, misses;
		double dt_s;
	};
	TickCounts rate_ticks_[kRateTicks] = {};
	int rate_next_ = 0;

	// Controller. ppm_: the trim on the knob; cmd_ppm_: where the controller
	// wants it, which the slew moves ppm_ to (without a slew limit the same).
	double ppm_ = 0;
	double cmd_ppm_ = 0;
	double slew_ppm_ = 0;
	double ff_ppm_ = 0;
	bool ff_valid_ = false;
	double integ_ppm_ = 0;
	double margin_us_ = 0;
	bool slot_mode_ = false;
	double target_lat_us_ = 0;  // capture -> vblank
	unsigned snaps_ = 0;        // target drops by whole refreshes, since the last summary
	uint64_t last_snap_log_us_ = 0;
	bool locked_ = false;
	// Frames coming in unevenly (a backlog on the link or in the decoder),
	// the camera's evenly (tick()): newest frames, the lock held, until the
	// uneven ones have left the window.
	static const uint64_t kMaxHoldUs = 8000000;
	bool holding_ = false;
	uint64_t hold_since_us_ = 0;
	uint64_t last_irregular_us_ = 0;
	unsigned hold_ratio_ = 0;
	int lock_ticks_ = 0;
	uint64_t last_tick_us_ = 0;
	unsigned last_ratio_ = 0;
	int summary_ticks_ = 0;  // ticks since the last logged summary
	FILE *dump_ = nullptr;
};

#endif
