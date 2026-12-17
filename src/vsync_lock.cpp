#include "vsync_lock.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include <spdlog/spdlog.h>
#include <xf86drm.h>

#include "osd.h"

// Phase controller. Trimming the refresh rate by p ppm moves the frames
// through the refresh by p * 1e-3 ms per second, so Kp = 200 ppm per ms of
// phase error closes the loop with a ~5 s time constant, slow against the
// 2 s sample window. The feed-forward carries the rate difference; the
// integral (~40 s) only takes up what it gets wrong (or all of it, without
// capture timestamps).
static const double kKp = 200.0;   // ppm per ms
static const double kKi = 5.0;     // ppm per ms per second
static const int kMaxPpm = 1000;   // the kernel knob's range
// The Artosyn pixel PLL takes a change of up to 1/2048 (488 ppm) in one
// write; a bigger one the kernel walks in steps, sleeping a frame per step,
// inside the write: a missed vblank here. The trim moves at most this far
// per write instead.
static const int kPclkStepPpm = 400;

// With a slew limit (slew_ppm per refresh) the trim takes seconds to come
// back from where a P loop would send it, and the phase overshoots by as
// much: at 1 ppm per refresh (60 ppm/s), 1000 ppm held while closing an 8 ms
// error carries on another 8 ms while it slews back. So the correction on
// top of the feed-forward is capped at the trim the slew can still bring
// back before the phase reaches its target, v = sqrt(2 a e) (a = the slew in
// ms/s^2, e the error in ms), times kBrake for the loop's own lag (0.5 s
// ticks). Under ~1.5 ms of error that cap lies above the P term (Kp 200 at
// 1 ms = 200 ppm, the cap 240), so a locked loop runs as without the limit.
static const double kBrake = 0.7;
// The falling target's slope goes into the trim as feed-forward; with a
// slew limit at most what the slew covers in this many seconds, so starting
// and stopping that fall moves the trim smoothly.
static const double kSlewFallS = 4;
// A knob reading this far from the trim we set: a modeset put it back on
// nominal behind our back.
static const double kKnobResyncPpm = 5;

// The median frame is held this far ahead of the late ones: spread_quantile_
// of the deviations from the median, kDefaultMarginUs until there are enough.
static const unsigned kDefaultMarginUs = 6000;

// Smoothness levels: the quantile and the margin limit go up together. Bench
// (P1 + VR04, 22 Mbit/s, 10 s window), drops relative to level 2 / wait over
// the median frame: 0: ~3x / 6.6 ms, 1: 1.6x / 8.1, 2: 1x / 9.5 (0.4 drops/s),
// 3: 0.6x / 11.2, 4: 0.36x / 13.3 (measured: 0.15 drops/s, +4.3 ms),
// 5: 0.27x / 14.6. The higher limits matter where the link's tail is longer
// than the bench's (in flight the margin sat at 12 ms).
//
// Beyond 5 a higher quantile or limit hardly helps: over 10 s, 0.999 is
// already the 2nd latest frame, and the rarer late frames are the ones the
// window hasn't seen yet. Levels 6 and 7 wait a fixed extra_ms on top of 5.
// Offline (scratchpad locksim.py, bench dumps P1 + VR04 / VRX Pro, with and
// without flight-like 15-40 ms stalls every ~25 s), drops per second and
// capture -> vblank latency:
//   5: 0.15-0.18 /s, 42-53 ms;  6 (+8 ms): 0.01-0.05 /s, +8 ms;
//   7 (+17 ms): 0.00-0.03 /s, +17 ms;  lock losses and unlocked time as 5.
// Measured (P1 + VR04 bench, 2 x 2 min each): 5: 0.09 /s at 42 ms, 6: 0.01 /s
// at 52 ms, 7: none at 58 ms, decode time unchanged.
// Raising the limit to 33 ms or the quantile to the window's latest frame
// instead removed less and lost the lock 3-5x as often (the margin swings).
// The extra wait keeps up to ~3 decoded frames waiting for their flip.
static const struct {
	double quantile, max_margin_ms, extra_ms;
} kSmoothness[VsyncLock::kSmoothnessLevels] = {
	{0.95, 6, 0},    {0.98, 9, 0},    {0.99, 12, 0},    {0.995, 14, 0},
	{0.998, 16, 0},  {0.999, 20, 0},  {0.999, 20, 8},   {0.999, 20, 17},
};

void VsyncLock::smoothness(int level, double *spread_quantile, double *max_margin_ms, double *extra_ms) {
	level = std::max(0, std::min(kSmoothnessLevels - 1, level));
	*spread_quantile = kSmoothness[level].quantile;
	*max_margin_ms = kSmoothness[level].max_margin_ms;
	*extra_ms = kSmoothness[level].extra_ms;
}

void VsyncLock::set_spread(double spread_quantile, double max_margin_ms, double extra_ms) {
	spread_quantile_.store(spread_quantile);
	max_margin_us_.store(max_margin_ms * 1000);
	extra_us_.store(extra_ms * 1000);
	spdlog::info("vsync lock: waits for {:.2f} % of the frames, margin up to {:.0f} ms, {:.0f} ms extra",
	             spread_quantile * 100, max_margin_ms, extra_ms);
}

// The target latency falls at most this share of what the trim can move the
// vblanks against the camera ((kMaxPpm - camera) ppm = us per second), its
// slope fed forward into the trim, so the vblanks follow it in phase. Falling
// faster only opened a phase error the loop then chased, the lock "lost" with
// its integral wound up: at Smoothness 5 the margin (the 2nd latest frame of
// 10 s) drops 5-10 ms whenever a late burst leaves the window, a lost lock
// every ~30 s in flight. It rises as before: a later slot at once is what
// saves the frames when the link gets slower. Offline, replaying a bench dump
// with flight-like stalls through this loop: 15 -> 1.6 losses per 18 min at
// Smoothness 5, the same drops and latency, fewer drops after a latency step.
static const double kTargetFallShare = 0.5;

// That pace is ~0.5 ms a second: fine for the margin's few ms, not for the
// hundreds a link queue adds. A flight at 5 MHz (11-23): the link held the
// frames back 200-500 ms for ~20 s, the lock locked onto that, and when the
// link came back the target needed ~15 min to fall again -- every frame
// waited ~330 ms for its vblank meanwhile. So once the target is at least
// kSnapRefreshes refreshes above where it should be, it drops by whole
// refreshes at once: each frame's due time moves by whole vblanks, so the
// phase (and the lock) stays; the frames waiting get skipped once, as after
// any late burst. What is left, less than a refresh, falls as before.
static const double kSnapRefreshes = 2;

// The frames waiting for their vblank hold decoder buffers: a CAPTURE buffer
// goes back only after a newer frame was shown (v4l2_decoder.h). Waiting
// longer than the spare buffers last starves the decoder -- in that flight
// it took no input for 100 ms at a time, the ring reader dropped its backlog
// every ~0.6 s and asked for an IDR each time, and the latency those stalls
// added kept the target up. The median frame never waits more than
// kMaxWaitFrames frame intervals: V4L2 keeps two CAPTURE buffers for frames
// waiting for their flip, the DVR re-encoder's one is free while it doesn't
// record (kExtraCaptureBuffers); the MPP pool has more. 3 intervals at 60 fps
// are 50 ms, above every Smoothness level's wait (level 7: ~40 ms), so only
// a target far off is cut.
static const double kMaxWaitFrames = 3;

// Locked once the error stays under kLockMs for kLockTicks ticks, lost when
// it exceeds kUnlockMs.
static const double kLockMs = 1.0, kUnlockMs = 3.0;
static const int kLockTicks = 4;

// The commit lead grows by a step whenever a commit misses its vblank (a
// miss repeats a frame), at most one step a second: starting the DVR's
// re-encode missed 11 vblanks within a second in flight, which is load, not
// a lead too short. It comes back a step per 10 s without a miss, to no less
// than where it started: VOP2 made every vblank at 2 ms on the VRX Pro, and
// its first misses came at 1.6 ms.
static const unsigned kMinLeadUs = 2000, kMaxLeadUs = 6000;
static const unsigned kLeadStepUs = 250, kLeadRelaxStepUs = 250;
static const uint64_t kLeadStepGapUs = 1000000, kLeadRelaxUs = 10000000;

// A capture interval off a whole number of camera frames by more than
// kStepUs is a step in the clock mapping: the camera itself is regular to a
// few us. The clock sync moves at most once per probe (500 ms), so one step
// per kStepGapUs is taken out, and only up to kMaxStepUs: its moves are a
// few ms. Anything bigger is the median period lagging the frames, a whole
// frame off (8.3 ms even at 120 fps): after a reconnect the frames come
// with gaps or at a lower rate for seconds, the median follows over several
// intervals, and every 400 ms one more 16.7 or 33.3 ms "step" passed and
// stayed, until the target latency went negative and every frame dropped.
static const double kStepUs = 300;
static const double kMaxStepUs = 5000;
static const uint64_t kStepGapUs = 400000;

static uint64_t monotonic_us() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

void VsyncLock::init(int drm_fd, uint32_t crtc_index, double period_us, uint32_t clock_khz, unsigned guard_us,
                     double spread_quantile, double spread_window_s, double max_margin_ms, double extra_ms,
                     double slew_ppm) {
	drm_fd_ = drm_fd;
	crtc_index_ = crtc_index;
	nominal_period_us_ = period_us_ = period_us;
	guard_us_ = guard_us;
	slew_ppm_ = std::max(0.0, slew_ppm);
	spread_quantile_.store(spread_quantile);
	max_margin_us_.store(max_margin_ms * 1000);
	extra_us_.store(extra_ms * 1000);
	deviations_.assign(std::max(120, (int)std::lround(spread_window_s * 1e6 / period_us)), 0.0);
	deviation_next_ = deviation_count_ = 0;

	// VOP2: debugfs names the DRM device by its minor, the video port by
	// the CRTC's index (VOP2 registers one CRTC per video port, in order).
	// The Artosyn VO has one CRTC and puts its pixel clock, which the
	// driver sets to the mode's at every modeset, on its device in sysfs.
	char path[96] = "";
	char pclk_path[96] = "";
	struct stat st;
	if (fstat(drm_fd, &st) == 0) {
		snprintf(path, sizeof(path), "/sys/kernel/debug/dri/%u/video_port%u/vsync_adjust",
		         minor(st.st_rdev), crtc_index);
		knob_fd_ = open(path, O_WRONLY | O_CLOEXEC);
		if (knob_fd_ < 0 && clock_khz) {
			snprintf(pclk_path, sizeof(pclk_path), "/sys/dev/char/%u:%u/device/pclk_hz",
			         major(st.st_rdev), minor(st.st_rdev));
			// Read back too: the slew starts from where a modeset left it.
			knob_fd_ = open(pclk_path, O_RDWR | O_CLOEXEC);
			if (knob_fd_ >= 0) {
				knob_nominal_hz_ = (uint64_t)clock_khz * 1000;
				snprintf(path, sizeof(path), "%s", pclk_path);
			}
		}
	}
	if (knob_fd_ < 0) {
		spdlog::warn("vsync lock: no {}{}{}: paced flips only, the refresh rate stays nominal", path,
		             pclk_path[0] ? " or " : "", pclk_path);
		return;
	}
	knob_reset_len_ = knob_nominal_hz_ ?
		snprintf(knob_reset_, sizeof(knob_reset_), "%llu\n", (unsigned long long)knob_nominal_hz_) :
		snprintf(knob_reset_, sizeof(knob_reset_), "0\n");
	spdlog::info("vsync lock: refresh period {:.3f} us, trimmed through {}, waits for {:.2f} % of the frames "
	             "(over {} frames, margin up to {:.0f} ms, {:.0f} ms extra)",
	             period_us, path, spread_quantile_.load() * 100, deviations_.size(), max_margin_us_.load() / 1000,
	             extra_us_.load() / 1000);
	if (slew_ppm_ > 0)
		spdlog::info("vsync lock: the trim moves at most {:g} ppm per refresh", slew_ppm_);
	// A previous run may have left a trim behind.
	write_knob(0);
}

void VsyncLock::reset_from_signal() {
	if (knob_fd_ >= 0)
		(void)!write(knob_fd_, knob_reset_, knob_reset_len_);
}

void VsyncLock::shutdown() {
	if (knob_fd_ < 0)
		return;
	write_knob(0);
	close(knob_fd_);
	knob_fd_ = -1;
}

// vsync_adjust takes whole ppm; pclk_hz Hz (0.007 ppm at 148.5 MHz).
bool VsyncLock::write_knob(double ppm) {
	char buf[24];
	const int n = knob_nominal_hz_ ?
		snprintf(buf, sizeof(buf), "%lld\n", (long long)std::llround(knob_nominal_hz_ * (1 + ppm / 1e6))) :
		snprintf(buf, sizeof(buf), "%ld\n", std::lround(ppm));
	if (write(knob_fd_, buf, n) != n) {
		static uint64_t last_warn_us = 0;
		const uint64_t now = monotonic_us();
		if (now - last_warn_us > 5000000) {
			last_warn_us = now;
			spdlog::warn("vsync lock: setting {:.1f} ppm failed: {}", ppm, strerror(errno));
		}
		return false;
	}
	ppm_ = ppm;
	return true;
}

// pclk_hz only (debugfs vsync_adjust is write-only).
bool VsyncLock::read_knob(double *ppm) {
	if (!knob_nominal_hz_)
		return false;
	char buf[24];
	const ssize_t n = pread(knob_fd_, buf, sizeof(buf) - 1, 0);
	if (n <= 0)
		return false;
	buf[n] = 0;
	const unsigned long long hz = strtoull(buf, nullptr, 10);
	if (!hz)
		return false;
	*ppm = ((double)hz / knob_nominal_hz_ - 1) * 1e6;
	return true;
}

void VsyncLock::set_ppm(double ppm) {
	if (knob_fd_ < 0)
		return;
	cmd_ppm_ = ppm;
	if (slew_ppm_ > 0) {
		// slew() takes it there. A modeset puts the kernel back on the
		// nominal rate behind our back: slew from where it is.
		double now;
		if (read_knob(&now)) {
			if (std::fabs(now - ppm_) > kKnobResyncPpm) {
				spdlog::info("vsync lock: the trim was reset to {:.0f} ppm (from {:.0f}), slewing on from there",
				             now, ppm_);
				ppm_ = now;
			}
		} else if (!knob_nominal_hz_) {
			write_knob(ppm_);
		}
		return;
	}
	if (knob_nominal_hz_)
		ppm = std::max(ppm_ - kPclkStepPpm, std::min(ppm_ + kPclkStepPpm, ppm));
	// Written even when unchanged: a modeset puts the kernel back on the
	// nominal rate behind our back.
	write_knob(ppm);
}

// Once per refresh: the trim one slew step closer to the controller's.
void VsyncLock::slew() {
	if (knob_fd_ < 0 || slew_ppm_ <= 0 || ppm_ == cmd_ppm_)
		return;
	write_knob(ppm_ + std::max(-slew_ppm_, std::min(slew_ppm_, cmd_ppm_ - ppm_)));
}

// q-quantile, partially reordering v.
static double quantile(std::vector<double> &v, double q) {
	const size_t i = (size_t)(q * (v.size() - 1));
	std::nth_element(v.begin(), v.begin() + i, v.end());
	return v[i];
}

// Under mutex_.
uint64_t VsyncLock::stable_capture(uint64_t capture_us, uint64_t t_us) {
	if (!capture_us)
		return 0;
	if (last_capture_us_) {
		const double d = (double)(int64_t)(capture_us - last_capture_us_);
		if (interval_count_ >= 5) {
			// The camera's frame period: the median interval, which lost
			// frames and the steps themselves don't move.
			std::vector<double> iv(intervals_, intervals_ + interval_count_);
			const double period = quantile(iv, 0.5);
			const double k = std::round(d / period);
			const double off = d - k * period;
			if (k >= 1 && k <= 8 && std::fabs(off) > kStepUs && std::fabs(off) <= kMaxStepUs &&
			    t_us - last_step_us_ >= kStepGapUs) {
				capture_corr_us_ -= (int64_t)std::llround(off);
				last_step_us_ = t_us;
				steps_++;
				largest_step_us_ = std::max(largest_step_us_, std::fabs(off));
			}
		}
		if (d > 0 && d < 1e6) {
			intervals_[interval_next_] = d;
			interval_next_ = (interval_next_ + 1) % kIntervals;
			if (interval_count_ < kIntervals)
				interval_count_++;
		}
	}
	last_capture_us_ = capture_us;
	return (uint64_t)((int64_t)capture_us + capture_corr_us_);
}

void VsyncLock::open_dump(const char *path_template) {
	char path[256];
	const time_t now = time(nullptr);
	struct tm tm;
	localtime_r(&now, &tm);
	if (!strftime(path, sizeof(path), path_template, &tm))
		return;
	dump_ = fopen(path, "w");
	if (dump_)
		spdlog::info("vsync lock: dumping timings to {}", path);
	else
		spdlog::warn("vsync lock: cannot write {}: {}", path, strerror(errno));
}

void VsyncLock::dump_vblank(uint32_t seq, uint64_t vblank_us, uint64_t capture_us) {
	if (dump_)
		fprintf(dump_, "V %u %llu %llu\n", seq, (unsigned long long)vblank_us,
		        (unsigned long long)capture_us);
}

uint64_t VsyncLock::frame_ready(uint64_t t_us, uint64_t capture_us, uint64_t rx_done_us,
                                uint64_t fed_us, uint32_t bytes) {
	std::lock_guard<std::mutex> lk(mutex_);
	const uint64_t stable_us = stable_capture(capture_us, t_us);
	if (dump_)
		fprintf(dump_, "F %llu %llu %llu %llu %llu %u\n", (unsigned long long)t_us,
		        (unsigned long long)capture_us, (unsigned long long)stable_us,
		        (unsigned long long)rx_done_us, (unsigned long long)fed_us, bytes);
	if (!vblank_known())
		return stable_us;
	double phase = std::fmod((double)(int64_t)(t_us - last_vbl_us_), period_us_);
	if (phase < 0)
		phase += period_us_;
	samples_[sample_next_] = {t_us, stable_us, phase};
	sample_next_ = (sample_next_ + 1) % kSamples;
	if (sample_count_ < kSamples)
		sample_count_++;
	return stable_us;
}

void VsyncLock::frame_dropped() {
	std::lock_guard<std::mutex> lk(mutex_);
	drops_++;
}

uint64_t VsyncLock::next_deadline(uint64_t now_us, uint32_t *target_seq, uint64_t *vblank_us) const {
	if (!vblank_known()) {
		*target_seq = 0;
		*vblank_us = now_us + lead_us_;
		return now_us;
	}
	// The vblanks run at last_vbl_us_ + k * period_us_: aim at the first one
	// whose commit deadline is still ahead.
	double k = std::ceil((double)(int64_t)(now_us + lead_us_ - last_vbl_us_) / period_us_);
	if (k < 1)
		k = 1;
	*target_seq = last_seq_ + (uint32_t)k;
	*vblank_us = last_vbl_us_ + (uint64_t)std::llround(k * period_us_);
	return *vblank_us - lead_us_;
}

void VsyncLock::vblank(uint32_t seq, uint64_t t_us) {
	std::lock_guard<std::mutex> lk(mutex_);
	if (vblank_known() && seq <= last_seq_) {
		// The same vblank twice, unless the counter restarted.
		if (t_us < last_vbl_us_ + (uint64_t)(period_us_ / 2))
			return;
		ref_us_ = 0;
	}
	// The refresh period, measured over ~2 s at a time: it follows the trim.
	if (!ref_us_) {
		ref_seq_ = seq;
		ref_us_ = t_us;
	} else if (seq - ref_seq_ >= 120) {
		const double p = (double)(t_us - ref_us_) / (seq - ref_seq_);
		if (std::fabs(p / nominal_period_us_ - 1.0) < 0.01)
			period_us_ = p;
		ref_seq_ = seq;
		ref_us_ = t_us;
	}
	last_seq_ = seq;
	last_vbl_us_ = t_us;
}

void VsyncLock::commit_landed(uint32_t target_seq, uint32_t landed_seq, uint64_t woke_us, uint64_t commit_us) {
	if (!target_seq || landed_seq <= target_seq)
		return;
	misses_++;
	const uint64_t now = monotonic_us();
	last_miss_us_ = now;
	if (lead_us_ < kMaxLeadUs && now - last_lead_step_us_ >= kLeadStepGapUs) {
		lead_us_ = std::min(lead_us_ + kLeadStepUs, kMaxLeadUs);
		last_lead_step_us_ = now;
		spdlog::info("vsync lock: commit missed its vblank by {} (woke {:.2f} ms, committed {:.2f} ms "
		             "after its deadline), lead now {:.2f} ms",
		             landed_seq - target_seq, woke_us / 1000.0, commit_us / 1000.0, lead_us_ / 1000.0);
	}
}

bool VsyncLock::wait_vblank() {
	unsigned type = DRM_VBLANK_RELATIVE;
	if (crtc_index_ == 1)
		type |= DRM_VBLANK_SECONDARY;
	else if (crtc_index_ > 1)
		type |= (crtc_index_ << DRM_VBLANK_HIGH_CRTC_SHIFT) & DRM_VBLANK_HIGH_CRTC_MASK;
	drmVBlank vbl = {};
	vbl.request.type = (drmVBlankSeqType)type;
	vbl.request.sequence = 1;
	if (drmWaitVBlank(drm_fd_, &vbl))
		return false;
	const uint64_t t_us = (uint64_t)vbl.reply.tval_sec * 1000000 + vbl.reply.tval_usec;
	vblank(vbl.reply.sequence, t_us);
	dump_vblank(vbl.reply.sequence, t_us, 0);
	return true;
}

// The late frames' margin over the median: spread_quantile_ of the
// deviations, smoothed.
void VsyncLock::update_margin() {
	double margin = kDefaultMarginUs;
	if (deviation_count_ >= 120) {
		std::vector<double> dev(deviations_.begin(), deviations_.begin() + deviation_count_);
		margin = std::max(0.0, std::min(max_margin_us_.load(), quantile(dev, spread_quantile_.load())));
	}
	margin_us_ = margin_us_ ? margin_us_ + 0.2 * (margin - margin_us_) : margin;
}

void VsyncLock::tick(uint64_t now_us) {
	slew();
	if (now_us - last_tick_us_ < kTickUs)
		return;
	const double dt_s = last_tick_us_ ? (now_us - last_tick_us_) / 1e6 : 0;
	const uint64_t prev_tick_us = last_tick_us_;
	last_tick_us_ = now_us;
	if (!prev_tick_us)
		last_lead_relax_us_ = now_us;

	std::vector<Sample> win;
	unsigned drops;
	{
		std::lock_guard<std::mutex> lk(mutex_);
		win.reserve(sample_count_);
		for (int i = 0; i < sample_count_; i++) {
			const Sample &s = samples_[(sample_next_ - sample_count_ + i + kSamples) % kSamples];
			if (now_us - s.t_us <= kWindowUs)
				win.push_back(s);
		}
		drops = drops_;
		drops_ = 0;
	}
	const unsigned misses = misses_;
	misses_ = 0;

	if (lead_us_ > kMinLeadUs && now_us - last_miss_us_ > kLeadRelaxUs &&
	    now_us - last_lead_relax_us_ > kLeadRelaxUs) {
		lead_us_ = std::max(lead_us_ - kLeadRelaxStepUs, kMinLeadUs);
		last_lead_relax_us_ = now_us;
	}

	// Lockable when the frames come every `ratio` refreshes (median interval,
	// which lost frames don't move).
	unsigned ratio = 0;
	double refreshes_per_frame = 0;
	if (win.size() >= 20) {
		std::vector<double> iv;
		iv.reserve(win.size() - 1);
		for (size_t i = 1; i < win.size(); i++)
			iv.push_back((double)(win[i].t_us - win[i - 1].t_us) / period_us_);
		refreshes_per_frame = quantile(iv, 0.5);
		const long r = std::lround(refreshes_per_frame);
		if (r >= 1 && r <= 4 && std::fabs(refreshes_per_frame - r) < 0.1)
			ratio = (unsigned)r;
	}

	// The same from the capture times: the camera's clock, which the link
	// doesn't move.
	unsigned camera_ratio = 0;
	if (win.size() >= 20) {
		std::vector<double> civ;
		civ.reserve(win.size() - 1);
		for (size_t i = 1; i < win.size(); i++)
			if (win[i].capture_us && win[i - 1].capture_us)
				civ.push_back((double)(int64_t)(win[i].capture_us - win[i - 1].capture_us) / period_us_);
		if (civ.size() >= win.size() / 2 && civ.size() >= 20) {
			const double c = quantile(civ, 0.5);
			const long r = std::lround(c);
			if (r >= 1 && r <= 4 && std::fabs(c - r) < 0.1)
				camera_ratio = (unsigned)r;
		}
	}

	// Frames coming in unevenly while the camera's come as before are a
	// backlog on the way, mostly the link's: building up as it fades (the
	// frames trickle in, 1.11 refreshes apart), bunching up as it drains or
	// after a stall (0.85, a stall of a second 0.45); the decoder falling
	// behind does the same. Waiting for their slots would only add the
	// backlog's latency, so the newest frame goes out at each vblank, as
	// without the lock. The lock itself holds: trim, camera rate, target,
	// margin. Thrown away as before, the lock started over each time, 10-30 s
	// at 1 ppm per refresh to a new phase, and at range the next fade came
	// first (a P1 HD VRX in flight went back to free running every few
	// seconds and seldom locked). The hold lasts until the irregular frames
	// have left the window, so they spoil neither the latency target nor the
	// margin; past kMaxHoldUs, or with the camera at another rate, the lock
	// starts over as before.
	if (!ratio && camera_ratio)
		last_irregular_us_ = now_us;
	const bool hold = holding_ ?
		camera_ratio == hold_ratio_ && now_us - last_irregular_us_ < kWindowUs &&
			now_us - hold_since_us_ < kMaxHoldUs :
		!ratio && camera_ratio && camera_ratio == last_ratio_ && slot_mode_;
	if (hold && !holding_) {
		holding_ = true;
		hold_since_us_ = now_us;
		hold_ratio_ = camera_ratio;
		spdlog::info("vsync lock: video at {:.2f} refreshes per frame, the camera's every {}: frames coming in "
		             "unevenly, the newest shown until they are even again, the lock holds",
		             refreshes_per_frame, camera_ratio);
	} else if (!hold && holding_) {
		holding_ = false;
		spdlog::info("vsync lock: hold over after {:.1f} s{}", (now_us - hold_since_us_) / 1e6,
		             ratio ? "" : ", starting over");
	}

	// How long the median frame waits from ready to its vblank: up to the
	// next commit deadline, then the lead.
	double wait_ms = 0;
	if (!win.empty()) {
		std::vector<double> w;
		w.reserve(win.size());
		for (const Sample &x : win)
			w.push_back(x.phase_us < period_us_ - lead_us_ ? period_us_ - x.phase_us
			                                               : 2 * period_us_ - x.phase_us);
		wait_ms = quantile(w, 0.5) / 1000.0;
	}

	double err_ms = 0;
	double slope_ppm = 0;  // the target latency's own move, fed forward
	double lat_p50_ms = 0, lat_p99_ms = 0, lat_max_ms = 0;
	if (holding_) {
		// Held: nothing moves.
	} else if (ratio) {
		// The camera's frame period from the capture timestamps: a trimmed
		// mean of the intervals, so a lost frame or a step in the clock
		// mapping only spoils one interval.
		std::vector<double> civ;
		for (size_t i = 1; i < win.size(); i++)
			if (win[i].capture_us && win[i - 1].capture_us)
				civ.push_back((double)(int64_t)(win[i].capture_us - win[i - 1].capture_us));
		if (civ.size() >= win.size() / 2 && civ.size() >= 20) {
			std::sort(civ.begin(), civ.end());
			const size_t cut = civ.size() / 10;
			double sum = 0;
			for (size_t i = cut; i < civ.size() - cut; i++)
				sum += civ[i];
			const double frame_us = sum / (civ.size() - 2 * cut);
			if (std::fabs(frame_us / (ratio * nominal_period_us_) - 1.0) < 0.005) {
				const double ff = (ratio * nominal_period_us_ / frame_us - 1.0) * 1e6;
				ff_ppm_ = ff_valid_ ? ff_ppm_ + 0.3 * (ff - ff_ppm_) : ff;
				ff_valid_ = true;
			}
		}

		// The frames' latency, from the capture timestamps.
		std::vector<double> lat;
		for (const Sample &x : win)
			if (x.capture_us)
				lat.push_back((double)(int64_t)(x.t_us - x.capture_us));
		bool use_latency = lat.size() >= win.size() / 2 && lat.size() >= 20;
		if (use_latency && quantile(lat, 0.5) < 0) {
			// Frames ready before they were captured: the capture times
			// are wrong. Undo the steps taken out of them and drop the
			// samples taken with them; until the capture times make sense
			// again, show the newest frame.
			std::lock_guard<std::mutex> lk(mutex_);
			if (capture_corr_us_ || now_us - last_bad_capture_log_us_ >= 10000000) {
				spdlog::warn("vsync lock: frames ready {:.1f} ms before their capture, {:+.1f} ms of clock "
				             "steps undone",
				             -quantile(lat, 0.5) / 1000, capture_corr_us_ / 1000.0);
				last_bad_capture_log_us_ = now_us;
			}
			capture_corr_us_ = 0;
			sample_count_ = 0;
			use_latency = false;
		}
		if (use_latency != slot_mode_)
			deviation_count_ = 0;  // a different kind of deviation

		if (use_latency) {
			// Each frame belongs to the vblank at capture + target latency:
			// the median latency, the late frames' margin over it, the
			// level's extra wait, the guard, and the commit lead.
			lat_max_ms = *std::max_element(lat.begin(), lat.end()) / 1000.0;
			lat_p99_ms = quantile(lat, 0.99) / 1000.0;
			const double median_lat = quantile(lat, 0.5);
			lat_p50_ms = median_lat / 1000.0;
			for (const Sample &x : win) {
				if (x.t_us <= prev_tick_us || !x.capture_us)
					continue;
				deviations_[deviation_next_] = (double)(int64_t)(x.t_us - x.capture_us) - median_lat;
				deviation_next_ = (deviation_next_ + 1) % (int)deviations_.size();
				if (deviation_count_ < (int)deviations_.size())
					deviation_count_++;
			}
			update_margin();
			double target = median_lat + margin_us_ + extra_us_.load() + guard_us_ + lead_us_;
			// No more waiting than the decoder's spare buffers last.
			const double max_wait_us = kMaxWaitFrames * ratio * period_us_;
			target = std::min(target, median_lat + max_wait_us);
			bool starving = false;
			if (slot_mode_ && dt_s > 0) {
				const double excess = target_lat_us_ - target;
				const double over_us = target_lat_us_ - (median_lat + max_wait_us);
				if (excess >= kSnapRefreshes * period_us_ && over_us > 0) {
					// Far too high and starving the decoder: the median
					// frame itself comes out of the decoder late, held up by
					// the frames waiting here, and with one buffer back per
					// vblank that backlog never drains (bench, 300 ms spike:
					// lowering the target by whole refreshes took ~10 s). So
					// the newest frame at each vblank for a tick: the decoder
					// catches up at its own speed, and the lock starts over
					// from fresh samples.
					starving = true;
					snaps_++;
					spdlog::info("vsync lock: target {:.1f} ms, frames wait {:.1f} ms, longer than the decoder's "
					             "buffers last: newest frames until it caught up, then the lock anew",
					             target_lat_us_ / 1000, (target_lat_us_ - median_lat) / 1000);
					std::lock_guard<std::mutex> lk(mutex_);
					sample_count_ = 0;
				} else {
					// Far too high (excess), or waiting longer than the
					// buffers last (over_us): down by whole refreshes at
					// once, the phase stays.
					int k = 0;
					if (over_us > 0)
						k = (int)std::ceil(over_us / period_us_);
					if (excess >= kSnapRefreshes * period_us_)
						k = std::max(k, (int)std::floor(excess / period_us_));
					if (k > 0) {
						if (now_us - last_snap_log_us_ >= 2000000) {
							last_snap_log_us_ = now_us;
							spdlog::info("vsync lock: target {:.1f} ms, frames wait {:.1f} ms ({:.1f} ms above "
							             "where it belongs): {} refreshes earlier at once",
							             target_lat_us_ / 1000, (target_lat_us_ - median_lat) / 1000,
							             excess / 1000, k);
						}
						target_lat_us_ -= k * period_us_;
						snaps_++;
					}
					double step = 0.2 * (target - target_lat_us_);
					double fall_ppm = kMaxPpm - (ff_valid_ ? ff_ppm_ : 0.0);
					if (slew_ppm_ > 0)
						fall_ppm = std::min(fall_ppm, slew_ppm_ * 1e6 / period_us_ * kSlewFallS);
					const double max_fall_us = kTargetFallShare * fall_ppm * dt_s;
					step = std::max(step, -max_fall_us);
					target_lat_us_ += step;
					// A later target needs later vblanks: a slower refresh.
					slope_ppm = -step / dt_s;
				}
			} else {
				target_lat_us_ = target;
			}
			slot_mode_ = !starving;
			wait_ms = starving ? 0 : (target_lat_us_ - median_lat) / 1000.0;

			// The due times against the vblanks (circular mean): the capture
			// grid is regular, so this hardly needs averaging.
			double s = 0, c = 0;
			for (const Sample &x : win) {
				if (!x.capture_us)
					continue;
				const double a = 2 * M_PI * ((double)(int64_t)(x.capture_us - last_vbl_us_) + target_lat_us_) / period_us_;
				s += std::sin(a);
				c += std::cos(a);
			}
			// Starting over: no phase to hold this tick.
			err_ms = starving ? 0 : std::atan2(s, c) / (2 * M_PI) * period_us_ / 1000.0;
		} else {
			slot_mode_ = false;
			// The newest frame goes out at each deadline: hold the median
			// frame's phase margin + guard before it. The phase is circular:
			// unwrap it around its circular mean.
			double s = 0, c = 0;
			for (const Sample &x : win) {
				const double a = 2 * M_PI * x.phase_us / period_us_;
				s += std::sin(a);
				c += std::cos(a);
			}
			const double mean = std::atan2(s, c) / (2 * M_PI) * period_us_;
			std::vector<double> u;
			u.reserve(win.size());
			for (const Sample &x : win) {
				double d = x.phase_us - mean;
				d -= period_us_ * std::round(d / period_us_);
				u.push_back(mean + d);
			}
			std::vector<double> sorted_u = u;
			const double median = quantile(sorted_u, 0.5);
			for (size_t i = 0; i < win.size(); i++) {
				if (win[i].t_us <= prev_tick_us)
					continue;
				deviations_[deviation_next_] = u[i] - median;
				deviation_next_ = (deviation_next_ + 1) % (int)deviations_.size();
				if (deviation_count_ < (int)deviations_.size())
					deviation_count_++;
			}
			update_margin();
			double e = median - (period_us_ - lead_us_ - guard_us_ - margin_us_);
			e -= period_us_ * std::round(e / period_us_);
			err_ms = e / 1000.0;
		}

		// Late frames need later vblanks: a slower refresh, negative ppm.
		const double base = (ff_valid_ ? ff_ppm_ : 0) + slope_ppm;
		const double integ = integ_ppm_ - kKi * err_ms * dt_s;
		double out = base - kKp * err_ms + integ;
		bool held = std::fabs(out) > kMaxPpm;
		if (slew_ppm_ > 0) {
			// No faster than the slew can stop the phase on target (kBrake).
			const double per_s = slew_ppm_ * 1e6 / period_us_;
			const double reach = per_s * kTickUs / 1e6;
			const double vmax =
				std::max(reach, kBrake * 1000 * std::sqrt(2 * per_s * 1e-3 * std::fabs(err_ms)));
			if (std::fabs(out - base) > vmax) {
				out = base + std::copysign(vmax, out - base);
				held = true;
			}
			if (std::fabs(out - ppm_) > reach)
				held = true;
		}
		// No integral wind-up while the output is held back: pinned at the
		// knob's limit, or by the slew.
		if (!held || std::fabs(integ) < std::fabs(integ_ppm_))
			integ_ppm_ = integ;
		const double cmd = std::max(-(double)kMaxPpm, std::min((double)kMaxPpm, out));
		set_ppm(slew_ppm_ > 0 ? cmd : (double)std::lround(cmd));

		if (std::fabs(err_ms) < kLockMs) {
			if (++lock_ticks_ >= kLockTicks && !locked_) {
				locked_ = true;
				spdlog::info("vsync lock: locked at {} ppm ({:+.0f} camera), frames every {} refresh(es), "
				             "margin {:.1f} ms, frames wait {:.1f} ms",
				             std::lround(ppm_), ff_valid_ ? ff_ppm_ : 0.0, ratio, margin_us_ / 1000, wait_ms);
			}
		} else if (std::fabs(err_ms) > kUnlockMs) {
			lock_ticks_ = 0;
			if (locked_) {
				locked_ = false;
				spdlog::info("vsync lock: lost, phase error {:.2f} ms", err_ms);
			}
		}
	} else {
		integ_ppm_ = 0;
		ff_valid_ = false;
		deviation_count_ = 0;
		margin_us_ = 0;
		slot_mode_ = false;
		set_ppm(0);
		lock_ticks_ = 0;
		if (locked_)
			spdlog::info("vsync lock: lost, no lockable video");
		locked_ = false;
	}
	if (ratio != last_ratio_ && !ratio && refreshes_per_frame > 0 && !holding_)
		spdlog::info("vsync lock: video at {:.2f} refreshes per frame, not lockable", refreshes_per_frame);
	last_ratio_ = holding_ ? hold_ratio_ : ratio;

	spdlog::debug("vsync lock: ratio {} {} err {:+.2f} ms margin {:.2f} ms wait {:.2f} ms latency {:.2f} ms "
	              "ppm {} ff {:+.0f} integ {:+.0f} lead {} us period {:.3f} us drops {} misses {}",
	              ratio, slot_mode_ ? "slots" : "newest", err_ms, margin_us_ / 1000, wait_ms,
	              target_lat_us_ / 1000, std::lround(ppm_), ff_valid_ ? ff_ppm_ : 0.0, integ_ppm_, lead_us_, period_us_,
	              drops, misses);

	rate_ticks_[rate_next_] = {drops, misses, dt_s};
	rate_next_ = (rate_next_ + 1) % kRateTicks;
	double rate_drops = 0, rate_misses = 0, rate_s = 0;
	for (const TickCounts &t : rate_ticks_) {
		rate_drops += t.drops;
		rate_misses += t.misses;
		rate_s += t.dt_s;
	}

	const char *state = holding_ ? "hold" : locked_ ? "locked" : ratio ? "locking" : win.size() >= 20 ? "free" : "idle";
	// For the log (support packages): a summary every ~10 s.
	if (++summary_ticks_ >= kRateTicks) {
		summary_ticks_ = 0;
		unsigned steps;
		double largest_step_us;
		{
			std::lock_guard<std::mutex> lk(mutex_);
			steps = steps_;
			largest_step_us = largest_step_us_;
			steps_ = 0;
			largest_step_us_ = 0;
		}
		spdlog::info("vsync lock: {} {} ppm, err {:+.1f} ms, margin {:.1f} wait {:.1f} lead {:.2f} ms, "
		             "latency p50 {:.1f} p99 {:.1f} max {:.1f} target {:.1f} ms; "
		             "last 10 s: {:.0f} drops, {:.0f} misses, {} clock steps (largest {:.1f} ms), "
		             "{} target drops",
		             state, std::lround(ppm_), err_ms, margin_us_ / 1000, wait_ms, lead_us_ / 1000.0, lat_p50_ms,
		             lat_p99_ms, lat_max_ms, target_lat_us_ / 1000, rate_drops, rate_misses, steps,
		             largest_step_us / 1000, snaps_);
		snaps_ = 0;
	}

	if (dump_) {
		fprintf(dump_, "T %llu %.0f %.0f %.0f %.0f %u %.0f\n", (unsigned long long)now_us, target_lat_us_, ppm_,
		        err_ms * 1000, margin_us_, lead_us_, ff_valid_ ? ff_ppm_ : 0.0);
		fflush(dump_);
	}

	void *batch = osd_batch_init(9);
	osd_add_str_fact(batch, "video.sync.state", NULL, 0, state);
	osd_add_bool_fact(batch, "video.sync.locked", NULL, 0, locked_ && !holding_);
	osd_add_int_fact(batch, "video.sync.ppm", NULL, 0, (int)std::lround(ppm_));
	osd_add_double_fact(batch, "video.sync.error_ms", NULL, 0, ratio ? err_ms : 0);
	osd_add_double_fact(batch, "video.sync.margin_ms", NULL, 0, margin_us_ / 1000);
	osd_add_double_fact(batch, "video.sync.wait_ms", NULL, 0, wait_ms);
	osd_add_double_fact(batch, "video.sync.lead_ms", NULL, 0, lead_us_ / 1000.0);
	osd_add_double_fact(batch, "video.sync.drops_per_s", NULL, 0, rate_s > 0 ? rate_drops / rate_s : 0);
	osd_add_double_fact(batch, "video.sync.misses_per_s", NULL, 0, rate_s > 0 ? rate_misses / rate_s : 0);
	osd_publish_batch(batch);
}
