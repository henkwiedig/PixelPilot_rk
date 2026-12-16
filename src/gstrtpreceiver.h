//
// Created by https://github.com/Consti10 on 09.04.24.
// https://github.com/OpenHD/FPVue_RK3566/tree/openhd
//

#ifndef FPVUE_GSTRTPRECEIVER_H
#define FPVUE_GSTRTPRECEIVER_H

#include <stdint.h>
#ifndef USE_SIMULATOR
#include <gst/gst.h>
#endif
#include <stdbool.h>
#ifdef __cplusplus
#include <thread>
#include <memory>
#include <vector>
#include <functional>
#include <mutex>
#include <atomic>
#include <string>
#include <deque>
#include <condition_variable>

#include "ring_restream.h"

#define MAX_PACKET_SIZE 4096
#define RTP_HEADER_LEN 12

enum class VideoCodec {
    UNKNOWN=0,
    H264,
    H265
};

static VideoCodec video_codec(const char * str) {
    if (!strcmp(str, "h264")) {
        return VideoCodec::H264;
    }
    if (!strcmp(str, "h265")) {
        return VideoCodec::H265;
    }
    return VideoCodec::UNKNOWN;
}

/**
 * @brief Uses gstreamer and appsink to expose the functionality of receiving and parsing
 * rtp h264 and h265.
 */
class GstRtpReceiver {
public:
    /**
     * The constructor is delayed, remember to use start_receiving()
     */
    explicit GstRtpReceiver(int udp_port, const VideoCodec& codec);
    explicit GstRtpReceiver(const char *s, const VideoCodec& codec);
    virtual ~GstRtpReceiver();
    // Enable receiving Opus audio muxed into the same RTP flow as the video
    // (distinguished by payload type). Must be called before start_receiving().
    // device is an ALSA device string ("" = system default); pt is the audio
    // RTP payload type (OpenIPC/majestic default 98).
    void configure_audio(bool enabled, const std::string& device, int pt, double volume = 1.0);
    // Toggle the Opus audio branch at runtime (e.g. from the OSD menu). Rebuilds
    // the live streaming pipeline; a no-op if the state is unchanged or while a
    // DVR file is playing (the choice then applies on the next switch_to_stream).
    void set_audio_enabled(bool enabled);
    // Reports the *effective* state (is the Opus branch actually up), not just the
    // intent — so the OSD switch reads off when the selected sink is unavailable
    // and audio has fallen back to video-only.
    bool get_audio_enabled() const { return m_audio_active; }
    // Select the ALSA output for audio: an /proc/asound/cards id (e.g.
    // "rockchiphdmi"), a full ALSA device string, or "" / "default" for the
    // system default. Rebuilds the live pipeline if audio is currently playing.
    void set_audio_device(const std::string& device);
    // Software output volume, 0.0..1.0 (1.0 = unity/100%). Applied live to the
    // pipeline's volume element (no rebuild); persists for the next build.
    void set_audio_volume(double volume);
    double get_audio_volume() const { return m_audio_volume; }
    // Depending on the codec, these are h264,h265 or mjpeg "frames" / frame buffers
    // The big advantage of gstreamer is that it seems to handle all those parsing quirks the best,
    // e.g. the frames on this cb should be easily passable to whatever decode api is available.
    typedef std::function<void(std::shared_ptr<std::vector<uint8_t>> frame)> NEW_FRAME_CALLBACK;
    // Slice mode: the live H.265 pipeline hands the callback one NAL at a
    // time, as soon as the depayloader has it, instead of whole access units
    // (no h265parse), so a decoder that takes a picture slice by slice
    // starts on it before it is all in. Set before start_receiving(). File
    // playback still hands out access units; nal_aligned() says which.
    void set_nal_mode(bool on) { m_nal_mode = on; }
    // Live video from a frame-shm ring (ar8030-transport-rx -R <name>) instead
    // of RTP on the UDP port: whole access units, or in slice mode one NAL per
    // callback as on the RTP path. Set before start_receiving().
    void set_frame_shm(const std::string& name) { m_frame_shm = name; }
    // With --audio: the air unit's RTP/Opus audio from this frame-shm ring
    // (ar8030-transport-rx -A <name>), into the same playback branch and DVR
    // audio tap as on the RTP path.
    void set_frame_shm_audio(const std::string& name) { m_frame_shm_audio = name; }
    bool nal_aligned() const { return m_nal_active.load(std::memory_order_relaxed); }
    // In the callback (on the pull thread): the buffer it was given ends an
    // access unit (it carried the RTP marker). Meaningful in NAL mode only.
    static bool last_buffer_au_end();
    void start_receiving(NEW_FRAME_CALLBACK cb);
    void stop_receiving();
    VideoCodec switch_to_file_playback(const char* file_path);
    void switch_to_stream();
    void fast_forward(double rate = 2.0);
    void fast_rewind(double rate = 2.0);
    void skip_duration(int64_t skip_ms);
    void normal_playback();
    void pause();
    void resume();
    // The codec the live pipeline is currently built for. When constructed with
    // VideoCodec::UNKNOWN ("auto") this defaults to H.265 in switch_to_stream()
    // and is updated if mid-stream detection flips it; valid only after
    // start_receiving()/switch_to_stream().
    VideoCodec get_active_codec() const { return m_video_codec; }
    // Invoked (on an internal thread) after a mid-stream codec switch has been
    // detected and the pipeline rebuilt, so the host can realign its decoder.
    void set_codec_changed_callback(std::function<void(VideoCodec)> cb);

    // --- DVR recording (in-pipeline; replaces the raw minimp4 recorder) -------
    // Records the live stream to mp4 via a splitmuxsink branch teed off the RTP
    // flow: native video (no re-encode) plus the muxed Opus audio when active,
    // so both tracks share one timebase and stay in sync (fixing the drift of
    // the old fixed-framerate raw muxer). Splitting by size and file naming are
    // handled here; the caller supplies the naming policy and size limit.
    //
    // base_path_fn returns the next recording's path WITHOUT extension (the
    // first file is <base>.mp4, size-splits are <base>_partN.mp4). It runs on
    // the pull thread when recording starts, so it may scan the output dir.
    void set_dvr_config(int64_t max_size_bytes, std::function<std::string()> base_path_fn);
    void dvr_set_max_size(int64_t max_size_bytes);
    // Request recording on/off. Safe from any thread including a signal handler:
    // it only stores intent (an atomic); the pull thread performs the pipeline
    // surgery on its next tick. Idempotent.
    void dvr_request_recording(bool on);
    bool dvr_is_recording() const { return m_dvr_active.load(std::memory_order_relaxed); }

    // --- Re-encode DVR (second recorder) --------------------------------------
    // Muxes the MPP-re-encoded video (pushed via dvr_reenc_push, e.g. from the
    // encoder's output callback) with the SAME Opus audio into a second mp4 via
    // its own appsrc->splitmuxsink branch. Unlike the raw recorder the video is
    // on a wall-clock timeline (not the RTP clock), so this is a live mux: each
    // picture is stamped as it comes in (appsrc do-timestamp), or, from the
    // V4L2 re-encoder, by its capture time -- sync is close but a small
    // constant offset may remain. codec is the re-encoder's output codec (sets
    // the appsrc caps).
    void dvr_reenc_set_config(VideoCodec codec, int64_t max_size_bytes, std::function<std::string()> base_path_fn);
    void dvr_reenc_request_recording(bool on);
    // ts_us: the picture's own time (CLOCK_MONOTONIC, us) -- the V4L2
    // re-encoder passes the camera's capture time -- or 0 to stamp it as it
    // comes in (do-timestamp).
    void dvr_reenc_push(std::shared_ptr<std::vector<uint8_t>> nal, uint64_t ts_us = 0);
    bool dvr_reenc_is_recording() const { return m_dvr_reenc_active.load(std::memory_order_relaxed); }
    // Roll the re-encode file if one is open: call after an encoder codec/
    // resolution/fps change, whose new SPS/dimensions cannot be applied to an
    // already-open mp4 track. A no-op when not recording.
    void dvr_reenc_roll();
    // Invoked (on the pull thread) right after the re-encode branch goes live, so
    // the host can force the encoder to emit a keyframe (splitmuxsink opens the
    // first fragment only on a keyframe).
    void set_dvr_reenc_on_start(std::function<void()> cb);
private:
    // Rebuild the pipeline for new_codec after a mid-stream switch is detected.
    void request_codec_switch(VideoCodec new_codec);
    std::string construct_gstreamer_pipeline();
    std::string construct_file_playback_pipeline(const char * file_path);
    void loop_pull_samples();
    void start_frame_shm();
    void loop_read_frame_shm();
    void loop_dvr_frame_shm();
    void loop_feed_frame_shm();
    void loop_read_frame_shm_audio();
    void on_frame_shm_entry(const uint8_t* slot, uint32_t len, std::vector<uint8_t>& au, bool& skip);
    void dvr_push_raw(const std::shared_ptr<std::vector<uint8_t>>& au);
    void queue_frame_shm_entry(const uint8_t* slot, uint32_t len);
    void on_new_sample(std::shared_ptr<std::vector<uint8_t>> sample);
    // Drain the pipeline bus (on the pull thread) so error/warning spam from a
    // failing sink can't accumulate unbounded, and fall back to video-only if the
    // audio sink dies — e.g. a USB headset unplugged mid-flight, which otherwise
    // spins alsasink at 100% CPU and grows memory until it's exhausted.
    void handle_bus_messages();
    // The gstreamer pipeline
    GstElement * m_gst_pipeline=nullptr;
    NEW_FRAME_CALLBACK m_cb;
    VideoCodec m_video_codec;
    // True when constructed with VideoCodec::UNKNOWN ("auto"): the pipeline
    // builds for H.265 and mid-stream codec-switch detection is enabled. False
    // when the user pinned a codec, in which case we never override their choice.
    bool m_auto_codec = false;
    // Audio (Opus) config. m_audio_enabled / m_audio_device are the user's intent
    // (what the CLI/menu asked for, and what get_audio_enabled() reports).
    // m_audio_active is the effective state after switch_to_stream() checks the
    // Opus/ALSA stack and the selected output device are usable; when the sink is
    // missing it drops to false (video-only) while the intent/selection is kept.
    bool m_audio_enabled = false;
    bool m_audio_active = false;
    std::string m_audio_device;
    double m_audio_volume = 1.0;
    int m_audio_pt = 98;
    // True while a switch_to_file_playback() pipeline is up (no live audio branch).
    bool m_file_playback = false;
    // Slice mode (set_nal_mode()), and whether the pipeline up now is built for it.
    bool m_nal_mode = false;
    std::string m_frame_shm;   // --frame-shm ring name, empty = RTP on the UDP port
    std::string m_frame_shm_audio; // --frame-shm-audio ring name
    std::unique_ptr<std::thread> m_ring_audio_thread;
    GstElement* m_ring_audio_src = nullptr; // the audio ring's appsrc in front of rtp_tee
    // Restream in frame-shm mode (no rtp_tee to tap): RTP packed from the ring.
    std::unique_ptr<RingRestream> m_ring_restream;
    bool m_ring_params_seen = false; // the decoder has had VPS/SPS since the (re)attach
    std::atomic<bool> m_nal_active{false};
    // Serializes switch_to_stream() so a menu audio-toggle and an automatic
    // codec-switch rebuild can never tear down/rebuild the pipeline at once.
    std::mutex m_stream_mutex;
    VideoCodec m_playback_codec = VideoCodec::UNKNOWN;
    // Notified after a detected mid-stream codec switch + pipeline rebuild.
    std::function<void(VideoCodec)> m_on_codec_changed;
    std::mutex m_codec_changed_mutex;
    int m_port;
    // appsink
    GstElement *m_app_sink_element = nullptr;
    bool m_pull_samples_run;
    std::unique_ptr<std::thread> m_pull_samples_thread=nullptr;
    // appsrc
    const char* unix_socket = nullptr;
    int sock = -1;
    bool m_read_socket_run = false;
    std::unique_ptr<std::thread> m_read_socket_thread;

    // dvr
    void set_playback_rate(double rate);
    double m_playback_rate = 1.0;
    bool m_is_paused = false;
    double m_pre_pause_rate = 1.0;

    // DVR record branch. All pipeline surgery runs on the pull thread (dvr_tick,
    // called each pull iteration), whose lifetime is bounded by the pipeline's
    // (started after PLAYING, joined before teardown), so it needs no extra lock
    // against switch_to_stream()/stop_receiving().
    void dvr_tick();
    void dvr_add_record_bin();
    void dvr_remove_record_bin();
    static gchar* dvr_format_location(GstElement* splitmux, guint fragment_id, gpointer user_data);
    std::atomic<bool> m_dvr_want{false};    // caller's intent (recording on/off)
    std::atomic<bool> m_dvr_active{false};  // record bin currently present
    int64_t m_dvr_max_size = 0;             // splitmuxsink max-size-bytes (0 = no split)
    std::function<std::string()> m_dvr_base_path_fn;
    std::mutex m_dvr_cfg_mutex;             // guards m_dvr_base_path_fn / m_dvr_max_size
    GstElement* m_dvr_rec_bin = nullptr;
    GstPad* m_dvr_tee_video_pad = nullptr;
    GstElement* m_dvr_raw_appsrc = nullptr; // frame-shm: the raw recorder's input
    std::mutex m_dvr_raw_src_mutex;         // guards it: pushed from the ring thread
    // Frames the raw recorder's input queue (dvr_vq) dropped because the
    // disk fell behind: counted on its "overrun" signal, logged by dvr_tick.
    static void dvr_raw_overrun(GstElement* queue, gpointer self);
    void dvr_log_raw_drops(bool final);
    std::atomic<uint64_t> m_dvr_raw_dropped{0};
    uint64_t m_dvr_raw_dropped_logged = 0;
    uint64_t m_dvr_raw_drop_log_ms = 0;
    guint m_dvr_queue_bytes = 0;            // dvr_vq's size for this recording
    bool m_dvr_queue_frames = false;        // it holds whole frames (frame-shm), not RTP packets
    std::unique_ptr<std::thread> m_dvr_thread; // frame-shm: DVR start/stop, bus; never the ring thread
    // frame-shm: the ring reader hands entries to the decoder's feed thread
    // through this queue, so a decoder that stops taking input for a moment
    // (the re-encoding DVR next to it) does not stop the reading of the ring.
    std::unique_ptr<std::thread> m_ring_feed_thread;
    std::mutex m_ring_q_mtx;
    std::condition_variable m_ring_q_cv;
    std::deque<std::vector<uint8_t>> m_ring_q; // whole entries, meta included; empty = reset
    std::deque<uint64_t> m_ring_q_t;           // when each was queued (steady clock, us)
    size_t m_ring_q_bytes = 0;
    bool m_ring_q_resync = false;              // backlog dropped: feed from the next picture on
    uint64_t m_ring_q_flushes = 0;
    GstPad* m_dvr_tee_audio_pad = nullptr;

    // Re-encode recorder (appsrc video + Opus). Same pull-thread-driven lifecycle
    // as the raw recorder; the appsrc is pushed to from the encoder thread, hence
    // its own guarding mutex.
    void dvr_reenc_tick();
    void dvr_add_reenc_bin();
    void dvr_remove_reenc_bin();
    std::atomic<bool> m_dvr_reenc_want{false};
    std::atomic<bool> m_dvr_reenc_active{false};
    std::atomic<bool> m_dvr_reenc_roll_pending{false};
    int64_t m_dvr_reenc_max_size = 0;
    VideoCodec m_dvr_reenc_codec = VideoCodec::H264;
    std::function<std::string()> m_dvr_reenc_base_path_fn;
    std::function<void()> m_dvr_reenc_on_start;
    std::mutex m_dvr_reenc_cfg_mutex;       // guards config + on_start
    GstElement* m_dvr_reenc_bin = nullptr;
    GstElement* m_dvr_reenc_appsrc = nullptr;
    std::mutex m_dvr_reenc_src_mutex;       // guards m_dvr_reenc_appsrc (pushed from encoder thread)
    // Own timestamps onto the branch's running time (dvr_reenc_push), guarded
    // by m_dvr_reenc_src_mutex; a new appsrc starts over.
    bool m_dvr_reenc_ts_anchored = false;
    int64_t m_dvr_reenc_ts_offset_ns = 0;
    GstClockTime m_dvr_reenc_last_pts = GST_CLOCK_TIME_NONE;
    // Its input bound (dvr_reenc_push): the appsrc's size, its codec (to find
    // the keyframe it resumes on) and whether it is dropping, guarded by
    // m_dvr_reenc_src_mutex; the drops counted for dvr_log_reenc_drops.
    guint m_dvr_reenc_queue_bytes = 0;
    VideoCodec m_dvr_reenc_push_codec = VideoCodec::H264;
    bool m_dvr_reenc_dropping = false;
    std::atomic<uint64_t> m_dvr_reenc_dropped{0};
    uint64_t m_dvr_reenc_dropped_logged = 0;
    uint64_t m_dvr_reenc_drop_log_ms = 0;
    void dvr_log_reenc_drops(bool final);
    // How long a recorder's stop may wait for its mp4 to be finished.
    gint64 dvr_finish_max_us() const;
    GstPad* m_dvr_reenc_tee_audio_pad = nullptr;
};
#endif


#ifdef __cplusplus
extern "C" {
#endif
void idr_set_enabled(bool enabled);
bool idr_get_enabled();
void restream_set_enabled(bool enabled);
bool restream_get_enabled();
void restream_scan_clients(char* buf, size_t buf_len);
void restream_set_manual_ip(const char* ip);
const char* restream_get_manual_ip();
void restream_set_pinned_ip(const char* ip);
void idr_request_record_start();
void idr_request_decoder_issue(const char* reason);
void idr_notify_decoded_frame();
#ifdef __cplusplus
}
#endif

#endif //FPVUE_GSTRTPRECEIVER_H
