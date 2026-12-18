#define MODULE_TAG "pixelpilot"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <assert.h>
#include <ctype.h>
#include <time.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <inttypes.h>
#include <signal.h>
#include <fstream>
#include <thread>
#include <chrono>
#include <atomic>
#include <queue>
#include <mutex>
#include <poll.h>
#include <condition_variable>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/mman.h>
#ifndef PIXELPILOT_V4L2
#include <rga/im2d.h>
#include <rga/rga.h>
#endif

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <linux/videodev2.h>
#include <linux/dma-buf.h>
#ifndef PIXELPILOT_V4L2
#include <rockchip/rk_mpi.h>
#endif
#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>
#include "spdlog/spdlog.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/sinks/rotating_file_sink.h"

extern "C" {
#include "main.h"
#include "drm.h"

#include "mavlink/common/mavlink.h"
#include "mavlink.h"
#include "input.h"
}

#include "osd.h"
#include "osd.hpp"
#include "wfbcli.hpp"
#include "dvr.h"
#include "video_encoder.h"
#include "gstrtpreceiver.h"
#ifdef PIXELPILOT_V4L2
#include "v4l2_decoder.h"
#endif
#include "scheduling_helper.hpp"
#include "time_util.h"
#include "timing_sei.h"
#include "vsync_lock.h"
#include "os_mon.hpp"
#include <filesystem>
#include "pixelpilot_config.h"
#include <iostream>
#include "WiFiMonitor.hpp"
#include "menu.h"
#include "mem_info.h"


#define READ_BUF_SIZE (1024*1024) // SZ_1M https://github.com/rockchip-linux/mpp/blob/ed377c99a733e2cdbcc457a6aa3f0fcd438a9dff/osal/inc/mpp_common.h#L179
#define MAX_FRAMES 24		// min 16 and 20+ recommended (mpp/readme.txt)

#define CODEC_ALIGN(x, a)   (((x)+(a)-1)&~((a)-1))

#define DEFAULT_CONFIG_PATH "/etc/pixelpilot.yaml"
YAML::Node config;

#define MSG_FIFO_NAME "/run/pixelpilot.msg"

#ifdef PIXELPILOT_V4L2
// The decoder. Its frame buffers are the display's (see v4l2_decoder.h).
static V4l2Decoder *v4l2_dec = nullptr;
typedef void *DecoderPacket;
#else
struct {
	MppCtx		  ctx;
	MppApi		  *mpi;
	
	struct timespec first_frame_ts;

	MppBufferGroup	frm_grp;
	struct {
		int prime_fd;
		uint32_t fb_id;
		uint32_t handle;
	} frame_to_drm[MAX_FRAMES];
} mpi;
typedef MppPacket DecoderPacket;
#endif

struct timespec frame_stats[1000];

struct modeset_output *output_list;
int frm_eos = 0;
int drm_fd = 0;
pthread_mutex_t video_mutex;

// Per-frame timing from ar8030-transport-rx's timing SEI (timing_sei.h).
// The feed side files it under the packet's MPP pts; the frame thread picks
// it up again by the decoded frame's pts and hands it to the display
// thread with the frame (under video_mutex, as timing_for_display), which
// attaches it to the page flip and publishes the latency facts from the
// flip event's vblank timestamp.
struct FrameTiming {
	uint64_t pts_us;       // fed to the decoder (also the MPP pts)
	uint64_t fed_us;       // all of it with the decoder: pts_us, or the last slice's append
	uint64_t decoded_us;   // decode_get_frame() handed the frame out
	struct timing_sei_v1 sei;
	uint32_t size;         // the access unit, bytes
};
static const int kFrameTimingSlots = 32;   // well above any decoder queue depth
static FrameTiming frame_timing[kFrameTimingSlots];
static std::mutex frame_timing_mutex;
static int frame_timing_next;
static FrameTiming timing_for_display;     // guarded by video_mutex; pts_us 0 = none

// --vsync-lock: the decoded frames waiting for their flip, oldest first,
// guarded by video_mutex. More than one can wait: the link delivers in
// bursts, so a frame can come in before the one ahead of it has gone out.
struct PacedFrame {
	int fb_id;
	uint64_t decoding_pts;
	FrameTiming timing;
	uint64_t capture_us;  // VsyncLock::frame_ready()'s, for due_us()
};
// Smoothness 7 keeps up to ~3 waiting after an early burst; the one beyond
// the array is dropped. (The V4L2 decoder simply waits for a free buffer.)
static const int kPacedFrames = 6;
static PacedFrame paced_frames[kPacedFrames];
static int paced_head, paced_count;

// Round robin: the oldest entry is overwritten, which only ever loses the
// timing of a frame the decoder dropped anyway.
static void frame_timing_store(uint64_t pts_us, const struct timing_sei_v1 &sei, uint32_t size,
                               uint64_t fed_us) {
	std::lock_guard<std::mutex> lk(frame_timing_mutex);
	frame_timing[frame_timing_next] = {pts_us, fed_us, 0, sei, size};
	frame_timing_next = (frame_timing_next + 1) % kFrameTimingSlots;
}

static void publish_latency_facts(const FrameTiming &f, uint64_t scanout_us);

static bool frame_timing_take(uint64_t pts_us, FrameTiming *out) {
	std::lock_guard<std::mutex> lk(frame_timing_mutex);
	for (FrameTiming &slot : frame_timing) {
		if (slot.pts_us == pts_us) {
			*out = slot;
			slot.pts_us = 0;
			return true;
		}
	}
	return false;
}
pthread_cond_t video_cond;
extern bool osd_update_ready;
extern bool gsmenu_enabled;
extern "C" void colmenu_set_developer(bool on);   // gsmenu/colmenu.c
int video_zpos = 1;

#ifndef PIXELPILOT_V4L2
void set_mpp_decoding_parameters(MppApi * mpi, MppCtx ctx);
#endif
static pthread_mutex_t mpp_reinit_mutex = PTHREAD_MUTEX_INITIALIZER;
static std::atomic<bool> mpp_reinit_pending{false};
// New decoder buffers went up behind the full-screen black placeholder: the next
// frame flipped to brings the video plane's own geometry (set_video_plane).
static std::atomic<bool> video_geometry_pending{false};

bool mavlink_dvr_on_arm = false;
bool osd_custom_message = false;
bool disable_vsync = false;
// --front-buffer: the video plane scans out one fixed buffer and every
// decoded frame is copied into it by RGA as soon as it leaves the decoder,
// instead of being flipped to at the next vblank. Lowest latency (no wait
// for the display at all), at the price of tearing where the raster happens
// to be during the copy.
bool front_buffer_mode = false;
// --vsync-lock: one paced page flip per refresh, and the refresh rate trimmed
// so the frames arrive just before their flip (vsync_lock.h).
bool vsync_lock_mode = false;
static unsigned vsync_lock_guard_us = 1000;
static int vsync_lock_smoothness = VsyncLock::kDefaultSmoothness;
static double vsync_lock_quantile = 0;       // 0: from the smoothness level
static double vsync_lock_window_s = 10;
static double vsync_lock_max_margin_ms = 0;  // 0: from the smoothness level
static double vsync_lock_slew_ppm = 0;       // 0: the trim steps as far as the kernel takes
static const char *vsync_lock_dump = nullptr;
static VsyncLock vsync_lock;
bool disable_gregidr = false;
uint32_t refresh_frequency_ms = 1000;

VideoCodec codec = VideoCodec::H265;
uint16_t listen_port = 5600;
const char* unix_socket = NULL;
// --frame-shm: live video from ar8030-transport-rx's frame-shm ring, not RTP.
const char* frame_shm = NULL;
const char* frame_shm_audio = NULL; // --frame-shm-audio: and its audio ring
// Opt-in Opus audio (muxed into the RTP stream, split by payload type).
bool audio_enabled = false;
std::string audio_device;   // empty = ALSA system default
int audio_pt = 98;          // OpenIPC/majestic default RTP payload type for audio
int audio_volume = 100;     // software output volume, percent (0..100)
char* dvr_template = NULL;
// Both DVR paths are now recorded in-pipeline by the receiver (raw off the RTP
// tee; re-encode via an appsrc fed by the MPP encoder below), each muxed with
// Opus via splitmuxsink. The minimp4 Dvr is retired.
VideoEncoder *reencoder = NULL;
EncoderParams reenc_params;
DvrMode dvr_mode = DVR_MODE_RAW;
bool dvr_osd   = false;
static int video_framerate = -1;
static bool dvr_filenames_with_sequence = false;
static int mp4_fragmentation_mode = 0;
static int64_t dvr_max_file_size = 4000000000LL;  // 4 GB (decimal), safe margin for VFAT 4 GiB limit
FrameProcessor *frame_proc = nullptr;
// Receiver owns the live pipeline AND the in-pipeline raw DVR recorder; declared
// here (not just before the extern "C" block) so the SIGUSR1 record-button
// handler can flip recording on it.
std::unique_ptr<GstRtpReceiver> receiver;
// Thread handles for the encoder and pacer — file-scope so live mode toggle can join them.
static pthread_t g_tid_enc   = 0;
static pthread_t g_tid_fproc = 0;

// Decoded frame geometry – updated in init_buffer(), used in __FRAME_THREAD__
uint32_t decoded_hor_stride = 0;
uint32_t decoded_ver_stride = 0;
OsSensors os_sensors; // TODO: pass as argument to `main_loop`
MenuAction airactions[MAX_ACTIONS];
size_t airactions_count;
MenuAction gsactions[MAX_ACTIONS];
size_t gsactions_count;

// Add global variables for plane id overrides
uint32_t video_plane_id_override = 0;
uint32_t osd_plane_id_override = 0;

WiFiMonitor wifi_monitor;
extern enum RXMode RXMODE;

bool enable_live_colortrans = false;
float live_colortrans_offset = -0.15f;
float live_colortrans_gain = 2.5f;
gamma_lut_controller lut_ctrl;

// The one buffer the video plane scans out in --front-buffer mode. Same
// kind of DRM dumb buffer as the decoder's own, so RGA copies between them
// exactly as the DVR's copy path already does.
static struct {
	uint32_t handle;
	int prime_fd = -1;
	uint32_t fb_id;
	uint32_t hor_stride, ver_stride;
} front_buf;
// Set by the frame thread after each copy, for the display thread's
// no-video / video-resumed bookkeeping (guarded by video_mutex).
static bool front_frame_ready = false;

static void front_buffer_free() {
	if (front_buf.fb_id) drmModeRmFB(drm_fd, front_buf.fb_id);
	if (front_buf.prime_fd >= 0) close(front_buf.prime_fd);
	if (front_buf.handle) {
		struct drm_mode_destroy_dumb dmd = {};
		dmd.handle = front_buf.handle;
		ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dmd);
	}
	front_buf.handle = 0;
	front_buf.prime_fd = -1;
	front_buf.fb_id = 0;
}

static bool front_buffer_alloc(uint32_t width, uint32_t height, uint32_t hor_stride, uint32_t ver_stride) {
	front_buffer_free();
	struct drm_mode_create_dumb dmcd = {};
	dmcd.bpp = 8;
	dmcd.width = hor_stride;
	dmcd.height = ver_stride * 2; // as the decoder buffers: NV12 fits in w x 1.5h
	if (ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dmcd)) return false;
	front_buf.handle = dmcd.handle;

	struct drm_prime_handle dph = {};
	dph.handle = dmcd.handle;
	dph.fd = -1;
	if (ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &dph)) { front_buffer_free(); return false; }
	front_buf.prime_fd = dph.fd;

	// Black until the first frame lands, rather than whatever the memory held.
	struct drm_mode_map_dumb dmmd = {};
	dmmd.handle = dmcd.handle;
	if (!ioctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &dmmd)) {
		void *map = mmap(NULL, dmcd.size, PROT_WRITE, MAP_SHARED, drm_fd, dmmd.offset);
		if (map != MAP_FAILED) {
			memset(map, 16, (size_t)hor_stride * ver_stride);                        // Y
			memset((uint8_t *)map + (size_t)hor_stride * ver_stride, 128, (size_t)hor_stride * ver_stride / 2); // UV
			munmap(map, dmcd.size);
		}
	}

	uint32_t handles[4] = {dmcd.handle, dmcd.handle, 0, 0};
	uint32_t pitches[4] = {hor_stride, hor_stride, 0, 0};
	uint32_t offsets[4] = {0, hor_stride * ver_stride, 0, 0};
	if (drmModeAddFB2(drm_fd, width, height, DRM_FORMAT_NV12, handles, pitches, offsets, &front_buf.fb_id, 0)) {
		front_buffer_free();
		return false;
	}
	front_buf.hor_stride = hor_stride;
	front_buf.ver_stride = ver_stride;
	return true;
}

// Copies a decoded frame into the scanned-out buffer. Returns the time the
// copy finished -- from then on the frame is on the glass, wherever the
// raster is -- or 0 on failure.
static uint64_t front_buffer_show(int src_fd) {
#ifdef PIXELPILOT_V4L2
	(void)src_fd;
	return 0;   // no copy engine: --front-buffer is off on this platform
#else
	rga_buffer_t src = wrapbuffer_fd_t(src_fd, output_list->video_frm_width, output_list->video_frm_height,
	                                   decoded_hor_stride, decoded_ver_stride, RK_FORMAT_YCbCr_420_SP);
	rga_buffer_t dst = wrapbuffer_fd_t(front_buf.prime_fd, output_list->video_frm_width,
	                                   output_list->video_frm_height, front_buf.hor_stride,
	                                   front_buf.ver_stride, RK_FORMAT_YCbCr_420_SP);
	if (imcopy(src, dst) != IM_STATUS_SUCCESS) {
		static uint64_t last_warn_ms = 0;
		if (get_time_ms() - last_warn_ms > 1000) {
			last_warn_ms = get_time_ms();
			spdlog::warn("front buffer: RGA copy failed");
		}
		return 0;
	}
	return get_time_us();
#endif
}

// A frame that a video frame was just flipped to: the decoder may get the
// ones before it back (v4l2_decoder.h). MPP recycles its own.
static inline void video_frame_shown(int fb_id) {
#ifdef PIXELPILOT_V4L2
	if (v4l2_dec && fb_id)
		v4l2_dec->shown((uint32_t)fb_id);
#else
	(void)fb_id;
#endif
}

#ifndef PIXELPILOT_V4L2
void init_buffer(MppFrame frame) {
	output_list->video_frm_width = mpp_frame_get_width(frame);
	output_list->video_frm_height = mpp_frame_get_height(frame);
	RK_U32 hor_stride = mpp_frame_get_hor_stride(frame);
	RK_U32 ver_stride = mpp_frame_get_ver_stride(frame);
	MppFrameFormat fmt = mpp_frame_get_fmt(frame);
	assert((fmt == MPP_FMT_YUV420SP) || (fmt == MPP_FMT_YUV420SP_10BIT));

	decoded_hor_stride = hor_stride;
	decoded_ver_stride = ver_stride;

	spdlog::info("Frame info changed {}({})x{}({})",
				 output_list->video_frm_width, hor_stride, output_list->video_frm_height, ver_stride);

	output_list->video_fb_x = 0;
	output_list->video_fb_y = 0;
	output_list->video_fb_width = output_list->mode.hdisplay;
	output_list->video_fb_height =output_list->mode.vdisplay;	

	osd_publish_uint_fact("video.width", NULL, 0, output_list->video_frm_width);
	osd_publish_uint_fact("video.height", NULL, 0, output_list->video_frm_height);

	// Drain any decoder-buffer refs held by the encoder pacer before freeing
	// the group.  Without this the group teardown races with the pacer's copy
	// loop and the buffer fds become invalid while still in use.
	if (frame_proc) frame_proc->drain_decoder_refs();

	if (mpi.frm_grp) {
		spdlog::debug("Freeing current mpp_buffer_group");

		// First clean up all DRM resources for existing frames
		for (int i = 0; i < MAX_FRAMES; i++) {
			if (mpi.frame_to_drm[i].fb_id) {
				drmModeRmFB(drm_fd, mpi.frame_to_drm[i].fb_id);
				mpi.frame_to_drm[i].fb_id = 0;
			}
			if (mpi.frame_to_drm[i].prime_fd >= 0) {
				close(mpi.frame_to_drm[i].prime_fd);
				mpi.frame_to_drm[i].prime_fd = -1;
			}
			if (mpi.frame_to_drm[i].handle) {
				struct drm_mode_destroy_dumb dmd = {
					.handle = mpi.frame_to_drm[i].handle,
				};
				ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dmd);
				mpi.frame_to_drm[i].handle = 0;
			}
		}
		
		mpp_buffer_group_clear(mpi.frm_grp);
		mpp_buffer_group_put(mpi.frm_grp);  // This is important to release the group
		mpi.frm_grp = NULL;
	}

	// create new external frame group and allocate (commit flow) new DRM buffers and DRM FB
	int ret = mpp_buffer_group_get_external(&mpi.frm_grp, MPP_BUFFER_TYPE_DRM);
	assert(!ret);			

	for (int i=0; i<MAX_FRAMES; i++) {
		
		// new DRM buffer
		struct drm_mode_create_dumb dmcd;
		memset(&dmcd, 0, sizeof(dmcd));
		dmcd.bpp = fmt==MPP_FMT_YUV420SP?8:10;
		dmcd.width = hor_stride;
		dmcd.height = ver_stride*2; // documentation say not v*2/3 but v*2 (additional info included)
		do {
			ret = ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dmcd);
		} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
		assert(!ret);
		// assert(dmcd.pitch==(fmt==MPP_FMT_YUV420SP?hor_stride:hor_stride*10/8));
		// assert(dmcd.size==(fmt == MPP_FMT_YUV420SP?hor_stride:hor_stride*10/8)*ver_stride*2);
		mpi.frame_to_drm[i].handle = dmcd.handle;
		
		// commit DRM buffer to frame group
		struct drm_prime_handle dph;
		memset(&dph, 0, sizeof(struct drm_prime_handle));
		dph.handle = dmcd.handle;
		dph.fd = -1;
		do {
			ret = ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &dph);
		} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
		assert(!ret);
		MppBufferInfo info;
		memset(&info, 0, sizeof(info));
		info.type = MPP_BUFFER_TYPE_DRM;
		info.size = dmcd.width*dmcd.height;
		info.fd = dph.fd;
		ret = mpp_buffer_commit(mpi.frm_grp, &info);
		assert(!ret);
		mpi.frame_to_drm[i].prime_fd = info.fd; // dups fd						
		if (dph.fd != info.fd) {
			ret = close(dph.fd);
			assert(!ret);
		}

		// allocate DRM FB from DRM buffer
		uint32_t handles[4], pitches[4], offsets[4];
		memset(handles, 0, sizeof(handles));
		memset(pitches, 0, sizeof(pitches));
		memset(offsets, 0, sizeof(offsets));
		handles[0] = mpi.frame_to_drm[i].handle;
		offsets[0] = 0;
		pitches[0] = hor_stride;						
		handles[1] = mpi.frame_to_drm[i].handle;
		offsets[1] = pitches[0] * ver_stride;
		pitches[1] = pitches[0];
		ret = drmModeAddFB2(drm_fd, output_list->video_frm_width, output_list->video_frm_height, DRM_FORMAT_NV12, handles, pitches, offsets, &mpi.frame_to_drm[i].fb_id, 0);
		assert(!ret);
	}

	// register external frame group
	ret = mpi.mpi->control(mpi.ctx, MPP_DEC_SET_EXT_BUF_GROUP, mpi.frm_grp);
	ret = mpi.mpi->control(mpi.ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL);

	uint32_t first_fb = mpi.frame_to_drm[0].fb_id;
	if (front_buffer_mode) {
		if (fmt != MPP_FMT_YUV420SP) {
			spdlog::warn("front buffer: 10-bit video is not supported, falling back to page flips");
			front_buffer_mode = false;
		} else if (!front_buffer_alloc(output_list->video_frm_width, output_list->video_frm_height, hor_stride, ver_stride)) {
			spdlog::warn("front buffer: allocation failed, falling back to page flips");
			front_buffer_mode = false;
		} else {
			first_fb = front_buf.fb_id;
		}
	}
	ret = modeset_perform_modeset(drm_fd, output_list, output_list->video_request, &output_list->video_plane, first_fb, output_list->video_frm_width, output_list->video_frm_height, video_zpos);
	assert(ret >= 0);

	// Both recorders take their dimensions/codec straight from the parsed
	// elementary stream (h26xparse -> mp4mux), so no explicit video params here.
}
#endif // !PIXELPILOT_V4L2

// Hands a decoded frame to the display thread -- or, with --front-buffer,
// copies it (from src_fd) into the scanned-out buffer right away. ats: when
// the decoder handed the frame out; feed_data_ts: its pts, when it was fed.
// Returns when the camera took the frame, on the ground clock (the vsync
// lock's steadied value when it runs), or 0 if the stream doesn't say.
static uint64_t display_decoded_frame(int fb_id, int src_fd, uint64_t feed_data_ts, const struct timespec &ats)
{
	int ret;
	FrameTiming timing;
	if (frame_timing_take(feed_data_ts, &timing))
		timing.decoded_us = (uint64_t)ats.tv_sec * 1000000 + ats.tv_nsec / 1000;
	else
		timing.pts_us = 0;

	if (front_buffer_mode) {
		// Copy straight into the scanned-out buffer, before the
		// decoder gets this buffer back.
		uint64_t shown_us = front_buffer_show(src_fd);
		if (shown_us) {
			if (timing.pts_us) publish_latency_facts(timing, shown_us);
			osd_publish_uint_fact("video.displayed_frame", NULL, 0, 1);
			osd_publish_uint_fact("video.decode_and_handover_ms", NULL, 0,
			                      (shown_us - feed_data_ts) / 1000);
		}
		ret = pthread_mutex_lock(&video_mutex);
		assert(!ret);
		front_frame_ready = true;
		ret = pthread_cond_signal(&video_cond);
		assert(!ret);
		ret = pthread_mutex_unlock(&video_mutex);
		assert(!ret);
		return timing.pts_us ? timing.sei.capture_ground_us : 0;
	}

	// send DRM FB to display thread
	const uint64_t capture_us = !vsync_lock_mode ? 0 :
		vsync_lock.frame_ready((uint64_t)ats.tv_sec * 1000000 + ats.tv_nsec / 1000,
		                       timing.pts_us ? timing.sei.capture_ground_us : 0,
		                       timing.pts_us ? timing.sei.rx_done_ground_us : 0,
		                       timing.pts_us ? timing.fed_us : 0, timing.pts_us ? timing.size : 0);
	ret = pthread_mutex_lock(&video_mutex);
	assert(!ret);
	if (vsync_lock_mode) {
		if (paced_count == kPacedFrames) {
			paced_head = (paced_head + 1) % kPacedFrames;
			paced_count--;
			vsync_lock.frame_dropped();
		}
		paced_frames[(paced_head + paced_count) % kPacedFrames] = {
			fb_id, feed_data_ts, timing, capture_us};
		paced_count++;
	} else {
		output_list->video_fb_id = fb_id;
		output_list->decoding_pts = feed_data_ts;
		timing_for_display = timing;
	}
	ret = pthread_cond_signal(&video_cond);
	assert(!ret);
	ret = pthread_mutex_unlock(&video_mutex);
	assert(!ret);
	if (vsync_lock_mode)
		return capture_us;
	return timing.pts_us ? timing.sei.capture_ground_us : 0;
}

// Decoder error/discard rates over time: these are otherwise completely
// silent unless they escalate to an (independently rate-limited) IDR
// request, but a storm of them is exactly the "poor-link period" signal that
// has correlated with rare RGA/GPU frame-conversion hiccups downstream --
// worth having in the log to line up against any later "frame conversion
// failed" error.
static void count_decoder_health(bool errinfo, bool discard, const struct timespec &ats)
{
	static uint64_t win_errinfo = 0, win_discard = 0, win_frames = 0;
	static time_t win_start = 0;
	win_frames++;
	if (errinfo) win_errinfo++;
	if (discard) win_discard++;
	if (win_start == 0) win_start = ats.tv_sec;
	if (ats.tv_sec - win_start >= 5) {
		if (win_errinfo || win_discard) {
			spdlog::warn("Decoder health: {} frames, errinfo={} discard={} in last {}s",
			             win_frames, win_errinfo, win_discard, ats.tv_sec - win_start);
		}
		win_errinfo = win_discard = win_frames = 0;
		win_start = ats.tv_sec;
	}
}

#ifdef PIXELPILOT_V4L2
extern int signal_flag;

// Frames from the old decoder buffers must not be flipped to any more: their
// framebuffers are about to go.
static void forget_pending_frames()
{
	int ret = pthread_mutex_lock(&video_mutex);
	assert(!ret);
	output_list->video_fb_id = 0;
	timing_for_display.pts_us = 0;
	paced_head = paced_count = 0;
	ret = pthread_mutex_unlock(&video_mutex);
	assert(!ret);
}

// New decoder buffers (a new stream, or new dimensions): puts the video
// plane on the new geometry.
static void init_v4l2_buffers(const V4l2Decoder::Frame &fmt)
{
	output_list->video_frm_width = fmt.width;
	output_list->video_frm_height = fmt.height;
	decoded_hor_stride = fmt.stride;
	decoded_ver_stride = fmt.plane_height;
	spdlog::info("Frame info changed {}({})x{}({})", fmt.width, fmt.stride, fmt.height, fmt.plane_height);

	output_list->video_fb_x = 0;
	output_list->video_fb_y = 0;
	output_list->video_fb_width = output_list->mode.hdisplay;
	output_list->video_fb_height = output_list->mode.vdisplay;

	osd_publish_uint_fact("video.width", NULL, 0, output_list->video_frm_width);
	osd_publish_uint_fact("video.height", NULL, 0, output_list->video_frm_height);

	// Black until the first frame is flipped to: the new buffers hold
	// nothing yet. The display thread has its own request in use.
	const uint32_t black = output_list->black_video_fb;
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	int ret;
	if (black && (fmt.width > output_list->mode.hdisplay || fmt.height > output_list->mode.vdisplay)) {
		// The placeholder is screen-sized and cannot carry a larger video's
		// geometry (a 1080p stream on a 720p screen: "invalid source
		// coordinates"). That commit failing also left the plane off the
		// CRTC when PixelPilot started into a running stream, and every
		// flip after it failed: black for good. So the geometry is checked
		// on the decoder's own buffer, the placeholder goes up full screen,
		// and the first frame brings the geometry along.
		ret = modeset_test_modeset(drm_fd, output_list, req, &output_list->video_plane, fmt.fb_id,
		                           output_list->video_frm_width, output_list->video_frm_height, video_zpos);
		drmModeAtomicFree(req);
		req = drmModeAtomicAlloc();
		if (ret >= 0) {
			set_drm_object_property(req, &output_list->connector, "CRTC_ID", output_list->crtc.id);
			set_drm_object_property(req, &output_list->crtc, "MODE_ID", output_list->mode_blob_id);
			set_drm_object_property(req, &output_list->crtc, "ACTIVE", 1);
			set_drm_object_property(req, &output_list->video_plane, "FB_ID", black);
			modeset_set_video_geometry(output_list, req, 1, video_zpos);
			ret = drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
			if (ret >= 0)
				video_geometry_pending.store(true, std::memory_order_release);
		}
	} else {
		ret = modeset_perform_modeset(drm_fd, output_list, req, &output_list->video_plane, black ? black : fmt.fb_id,
		                              output_list->video_frm_width, output_list->video_frm_height, video_zpos);
	}
	drmModeAtomicFree(req);
	if (ret < 0)
		spdlog::error("Video plane: no mode for {}x{}", fmt.width, fmt.height);
}

// __FRAME_THREAD__
//
// - takes the decoder's frames as they come out and hands them to the
//   display thread (and the DVR re-encoder)
// - on a new stream format, has the decoder reallocate its frame buffers

void *__FRAME_THREAD__(void *param)
{
	SchedulingHelper::set_thread_params_max_realtime("FRAME_THREAD",SchedulingHelper::PRIORITY_REALTIME_MID);
	pthread_setname_np(pthread_self(), "__FRAME");
	int idle_after_stop = 0;

	while (!frm_eos) {
		pthread_mutex_lock(&mpp_reinit_mutex);
		if (mpp_reinit_pending.load(std::memory_order_acquire) || !v4l2_dec->is_open()) {
			// Decoder is being reinitialized — release lock and wait
			pthread_mutex_unlock(&mpp_reinit_mutex);
			if (signal_flag)
				break;
			usleep(5000);
			continue;
		}
		V4l2Decoder::Frame f;
		const V4l2Decoder::Result r = v4l2_dec->next(&f, 100);
		struct timespec ats;
		clock_gettime(CLOCK_MONOTONIC, &ats);
		switch (r) {
		case V4l2Decoder::Result::Frame: {
			static uint64_t stat_start_us, stat_frames;
			const uint64_t now_us = (uint64_t)ats.tv_sec * 1000000 + ats.tv_nsec / 1000;
			stat_frames++;
			if (!stat_start_us)
				stat_start_us = now_us;
			if (now_us - stat_start_us >= 5000000) {
				spdlog::debug("V4L2 decoder: {:.1f} fps, decode {} us after feeding",
				              stat_frames * 1e6 / (now_us - stat_start_us), now_us - f.pts_us);
				stat_frames = 0;
				stat_start_us = now_us;
			}
			}
			idr_notify_decoded_frame();
			if (f.error)
				idr_request_decoder_issue("decoder-errinfo");
			count_decoder_health(f.error, false, ats);
			{
				const uint64_t capture_us = display_decoded_frame((int)f.fb_id, f.dmabuf_fd, f.pts_us, ats);
				if (frame_proc != nullptr)
					frame_proc->push_latest(v4l2_dec, f, capture_us,
					                        (uint64_t)ats.tv_sec * 1000000 + ats.tv_nsec / 1000);
			}
			break;
		case V4l2Decoder::Result::FormatChanged:
			forget_pending_frames();
			if (frame_proc) frame_proc->drain_decoder_refs();
			if (v4l2_dec->reconfigure())
				init_v4l2_buffers(v4l2_dec->format());
			break;
		case V4l2Decoder::Result::Eos:
			frm_eos = 1;
			break;
		case V4l2Decoder::Result::Timeout:
			// No end-of-stream comes from a decoder that never saw a picture.
			if (signal_flag && ++idle_after_stop >= 10)
				frm_eos = 1;
			break;
		case V4l2Decoder::Result::Error:
			if (signal_flag)
				frm_eos = 1;
			pthread_mutex_unlock(&mpp_reinit_mutex);
			usleep(10000);
			continue;
		}
		pthread_mutex_unlock(&mpp_reinit_mutex);
	}
	frm_eos = 1;
	spdlog::info("Frame thread done.");
	return nullptr;
}
#else
// __FRAME_THREAD__
//
// - allocate DRM buffers and DRM FB based on frame size
// - pick frame in blocking mode and output to screen overlay

void *__FRAME_THREAD__(void *param)
{
	SchedulingHelper::set_thread_params_max_realtime("FRAME_THREAD",SchedulingHelper::PRIORITY_REALTIME_MID);
	int i, ret;
	MppFrame  frame  = NULL;
	uint64_t last_frame_time;
	pthread_setname_np(pthread_self(), "__FRAME");

	while (!frm_eos) {
		struct timespec ts, ats;

		assert(!frame);
		pthread_mutex_lock(&mpp_reinit_mutex);
		if (mpp_reinit_pending.load(std::memory_order_acquire)) {
			// Decoder is being reinitialized — release lock and wait
			pthread_mutex_unlock(&mpp_reinit_mutex);
			usleep(5000);
			continue;
		}
		ret = mpi.mpi->decode_get_frame(mpi.ctx, &frame);
		pthread_mutex_unlock(&mpp_reinit_mutex);
		if (mpp_reinit_pending.load(std::memory_order_acquire)) {
			// Reinit started while we were blocked — discard result
			if (frame) {
				mpp_frame_deinit(&frame);
				frame = NULL;
			}
			continue;
		}
		assert(!ret);
		clock_gettime(CLOCK_MONOTONIC, &ats);
		if (frame) {
			if (mpp_frame_get_info_change(frame)) {
				// new resolution
				init_buffer(frame);
			} else {
				// regular frame received
				idr_notify_decoded_frame();
				const RK_U32 errinfo = mpp_frame_get_errinfo(frame);
				const RK_U32 discard = mpp_frame_get_discard(frame);
				if (errinfo || discard) {
					const char* reason = "decoder-issue";
					if (errinfo && discard) {
						reason = "decoder-errinfo+discard";
					} else if (errinfo) {
						reason = "decoder-errinfo";
					} else if (discard) {
						reason = "decoder-discard";
					}
					idr_request_decoder_issue(reason);
				}
				count_decoder_health(errinfo, discard, ats);
				if (!mpi.first_frame_ts.tv_sec) {
					ts = ats;
					mpi.first_frame_ts = ats;
				}

				MppBuffer buffer = mpp_frame_get_buffer(frame);
				if (buffer && !discard) {
					output_list->video_poc = mpp_frame_get_poc(frame);
					uint64_t feed_data_ts =  mpp_frame_get_pts(frame);

					MppBufferInfo info;
					ret = mpp_buffer_info_get(buffer, &info);
					assert(!ret);
					for (i=0; i<MAX_FRAMES; i++) {
						if (mpi.frame_to_drm[i].prime_fd == info.fd) break;
					}
					assert(i!=MAX_FRAMES);

					ts = ats;

					// --front-buffer copies before the decoder gets this
					// buffer back (mpp_frame_deinit below).
					const uint64_t capture_us =
						display_decoded_frame((int)mpi.frame_to_drm[i].fb_id, info.fd, feed_data_ts, ats);

					if (frame_proc != nullptr &&
					    decoded_hor_stride > 0 && decoded_ver_stride > 0) {
						MppFrameFormat fmt = mpp_frame_get_fmt(frame);
						frame_proc->push_latest(buffer,
						                       output_list->video_frm_width,
						                       output_list->video_frm_height,
						                       decoded_hor_stride,
						                       decoded_ver_stride, fmt, capture_us,
						                       (uint64_t)ats.tv_sec * 1000000 + ats.tv_nsec / 1000);
					}
				} else {
					spdlog::warn("dropping frame (buffer={}, discard={})", buffer ? "ok" : "null", discard);
				}
			}
			
			frm_eos = mpp_frame_get_eos(frame);
			mpp_frame_deinit(&frame);
			frame = NULL;
		} else assert(0);
	}
	spdlog::info("Frame thread done.");
	return nullptr;
}
#endif // PIXELPILOT_V4L2


// A page flip carrying a frame with timing (see FrameTiming): the flip
// event's vblank timestamp is when that frame starts being scanned out.
struct FlipTiming {
	bool in_use;
	FrameTiming frame;
};
static const int kFlipTimingSlots = 8;
static FlipTiming flip_timing[kFlipTimingSlots];
static int flip_timing_next;

// Per-frame latency, published as averages a few times a second. Every
// widget showing one of these facts is redrawn when it changes, and the
// OSD flush copies the whole 1920x1080 ARGB plane (8 MB): at the display's
// frame rate that memory traffic starved scan-out and the screen flickered
// black. Averages over LATENCY_PUBLISH_US are also what can be read on
// screen; the worst frame is kept separately, over a whole second.
static const uint64_t LATENCY_PUBLISH_US = 200000;

enum LatencyField {
	LAT_CAPTURE_TO_DISPLAY, LAT_AIR, LAT_GROUND, LAT_SYNC, LAT_PIPELINE, LAT_DECODE, LAT_DISPLAY,
	LAT_ENCODE, LAT_LINK, LAT_FIELDS
};
static const char *const kLatencyFacts[LAT_FIELDS] = {
	"video.latency.capture_to_display_ms", "video.latency.air_ms", "video.latency.ground_ms",
	"video.latency.sync_uncertainty_ms", "video.latency.pipeline_ms", "video.latency.decode_ms",
	"video.latency.display_ms", "video.latency.encode_ms", "video.latency.link_ms",
};

static void publish_latency_facts(const FrameTiming &f, uint64_t scanout_us) {
	const struct timing_sei_v1 &t = f.sei;
	const double capture_to_display_ms = ((double)scanout_us - (double)t.capture_ground_us) / 1000.0;
	if (capture_to_display_ms < 0 || capture_to_display_ms > 5000)
		return; // clock mapping not settled (or an air reboot mid-flight): no number beats a wrong one

	double v[LAT_FIELDS];
	v[LAT_CAPTURE_TO_DISPLAY] = capture_to_display_ms;
	v[LAT_AIR] = ((double)t.rx_done_ground_us - (double)t.capture_ground_us) / 1000.0;
	v[LAT_GROUND] = capture_to_display_ms - v[LAT_AIR];
	v[LAT_SYNC] = t.sync_uncertainty_us / 1000.0;
	// The ground segment split up. All on this machine's clock, so none of
	// it carries the sync uncertainty: rx done -> fed to MPP (RTP +
	// GStreamer), fed -> decoded frame out (hardware decode + MPP's own
	// queueing), decoded -> scan-out (handover + waiting for the flip).
	// A picture fed slice by slice counts as fed with its last slice.
	v[LAT_PIPELINE] = ((double)f.fed_us - (double)t.rx_done_ground_us) / 1000.0;
	v[LAT_DECODE] = ((double)f.decoded_us - (double)f.fed_us) / 1000.0;
	v[LAT_DISPLAY] = ((double)scanout_us - (double)f.decoded_us) / 1000.0;
	const bool have_encode = t.flags & TIMING_SEI_FLAG_ENCODE;
	v[LAT_ENCODE] = t.encode_us / 1000.0;
	v[LAT_LINK] = v[LAT_AIR] - v[LAT_ENCODE];

	static double sum[LAT_FIELDS];
	static unsigned n = 0, n_encode = 0;
	static uint64_t window_start_us = 0;
	for (int i = 0; i < LAT_FIELDS; i++)
		if (have_encode || (i != LAT_ENCODE && i != LAT_LINK)) sum[i] += v[i];
	n++;
	if (have_encode) n_encode++;

	if (scanout_us - window_start_us >= LATENCY_PUBLISH_US) {
		for (int i = 0; i < LAT_FIELDS; i++) {
			const unsigned cnt = (i == LAT_ENCODE || i == LAT_LINK) ? n_encode : n;
			if (cnt) osd_publish_double_fact(kLatencyFacts[i], NULL, 0, sum[i] / cnt);
			sum[i] = 0;
		}
		osd_publish_uint_fact("video.frames_lost", NULL, 0, t.frames_lost);
		n = n_encode = 0;
		window_start_us = scanout_us;
	}

	// Worst frame of each second: a latency spike lasts a frame or two,
	// which an average hides.
	static double max_ms = 0;
	static uint64_t max_start_us = 0;
	if (capture_to_display_ms > max_ms) max_ms = capture_to_display_ms;
	if (scanout_us - max_start_us >= 1000000) {
		osd_publish_double_fact("video.latency.capture_to_display_max_ms", NULL, 0, max_ms);
		max_ms = 0;
		max_start_us = scanout_us;
	}
}

// The latest page flip event: the vblank it went out at.
static bool flip_seen;
static uint32_t flip_seq;
static uint64_t flip_us;

static void on_page_flip(int fd, unsigned int sequence, unsigned int tv_sec, unsigned int tv_usec, void *user_data) {
	(void)fd;
	flip_seen = true;
	flip_seq = sequence;
	flip_us = (uint64_t)tv_sec * 1000000 + tv_usec;
	FlipTiming *ft = (FlipTiming *)user_data;
	if (!ft || !ft->in_use) return;
	ft->in_use = false;
	publish_latency_facts(ft->frame, (uint64_t)tv_sec * 1000000 + tv_usec);
}

// Reads whatever page-flip events have arrived, waiting up to timeout_ms
// for the first one.
static void drain_flip_events(int timeout_ms) {
	struct pollfd pfd = {drm_fd, POLLIN, 0};
	drmEventContext ev = {};
	ev.version = 2;
	ev.page_flip_handler = on_page_flip;
	while (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN)) {
		drmHandleEvent(drm_fd, &ev);
		timeout_ms = 0;
	}
}

// The video plane and the no-video backdrop, shared by both flip loops.
struct DisplayPlaneState {
	uint64_t last_video_frame_ms = 0;
	bool video_showing_black = false;
};

enum class PlaneChange {
	None,     // nothing on the video plane that needs a vsynced flip
	Flip,     // a decoded frame
	Modeset,  // the plane's geometry changes, to or from the backdrop
};

// Puts the video plane into output_list->video_request: a decoded frame, the
// --front-buffer buffer coming back from the backdrop, or a full-screen black
// frame once no video has arrived for a while (also true at startup), so
// straight-alpha OSD blends over black instead of an empty CRTC. Both planes
// stay in each commit, so the modeset that (re)attaches the black frame
// doesn't reset the OSD plane.
static PlaneChange set_video_plane(DisplayPlaneState &st, int fb_id, bool front_frame) {
	static const uint64_t NO_VIDEO_BLACK_MS = 5000;
	int ret;

	const bool geometry_pending = (fb_id != 0 || front_frame) &&
		video_geometry_pending.exchange(false, std::memory_order_acq_rel);
	if (fb_id != 0) {
		ret = set_drm_object_property(output_list->video_request, &output_list->video_plane, "FB_ID", fb_id);
		assert(ret>0);
		st.last_video_frame_ms = get_time_ms();
		if (st.video_showing_black || geometry_pending) {
			// Video resumed: restore the real (aspect-scaled) geometry.
			modeset_set_video_geometry(output_list, output_list->video_request, 0, video_zpos);
			st.video_showing_black = false;
			return PlaneChange::Modeset;
		}
		return PlaneChange::Flip;
	}
	if (front_frame) {
		// --front-buffer: the frame thread already put this frame on
		// screen. The plane only needs touching when it comes back from
		// the no-video backdrop.
		st.last_video_frame_ms = get_time_ms();
		if (st.video_showing_black || geometry_pending) {
			ret = set_drm_object_property(output_list->video_request, &output_list->video_plane, "FB_ID", front_buf.fb_id);
			assert(ret>0);
			modeset_set_video_geometry(output_list, output_list->video_request, 0, video_zpos);
			st.video_showing_black = false;
			return PlaneChange::Modeset;
		}
		return PlaneChange::None;
	}
	if (output_list->black_video_fb &&
	    (get_time_ms() - st.last_video_frame_ms) > NO_VIDEO_BLACK_MS) {
		// Re-asserted each idle commit so a stray modeset elsewhere can't
		// leave the video plane empty.
		ret = set_drm_object_property(output_list->video_request, &output_list->video_plane, "FB_ID", output_list->black_video_fb);
		assert(ret>0);
		modeset_set_video_geometry(output_list, output_list->video_request, 1, video_zpos);
		if (!st.video_showing_black) {
			st.video_showing_black = true;
			return PlaneChange::Modeset;   // (re)attach the video plane
		}
	}
	return PlaneChange::None;
}

// Puts the OSD plane into output_list->video_request and holds osd_mutex
// until unlock_osd_plane() after the commit, so the OSD thread can't swap
// its buffers in between.
static void set_osd_plane() {
	if (!enable_osd)
		return;
	int ret = pthread_mutex_lock(&osd_mutex);
	assert(!ret);
	// gl_fb_id is 0 until the OSD GL pass has run on this buffer, and
	// always 0 without a GPU (OSD GL init failed): FB_ID=0 on an
	// enabled plane makes every commit fail with EINVAL, so show the
	// untransformed OSD instead.
	struct modeset_buf *osd_buf = &output_list->osd_bufs[output_list->osd_buf_switch];
	uint32_t osd_fb = (enable_live_colortrans && osd_buf->gl_fb_id) ? osd_buf->gl_fb_id : osd_buf->fb;
	ret = set_drm_object_property(output_list->video_request, &output_list->osd_plane, "FB_ID", osd_fb);
	assert(ret>0);
}

static void unlock_osd_plane() {
	if (!enable_osd)
		return;
	int ret = pthread_mutex_unlock(&osd_mutex);
	assert(!ret);
}

// A frame with timing asks for the flip event, whose vblank timestamp is the
// moment it starts being scanned out.
static FlipTiming *flip_timing_slot(const FrameTiming &timing) {
	FlipTiming *ft = &flip_timing[flip_timing_next];
	flip_timing_next = (flip_timing_next + 1) % kFlipTimingSlots;
	ft->in_use = true;
	ft->frame = timing;
	return ft;
}

static void report_commit_error(int commit_ret, uint32_t flags) {
	if (commit_ret == -EBUSY && (flags & DRM_MODE_ATOMIC_NONBLOCK)) {
		// Previous flip still pending — this frame is dropped.
		spdlog::debug("Atomic commit EBUSY, frame dropped");
		return;
	}
	static uint64_t last_commit_warn_ms = 0;
	uint64_t warn_now = get_time_ms();
	if (warn_now - last_commit_warn_ms > 1000) {
		last_commit_warn_ms = warn_now;
		spdlog::warn("drmModeAtomicCommit failed: {}", commit_ret);
	}
}

// Flips as the frames come: a blocking, vsynced commit per decoded frame
// (NONBLOCK with --disable-vsync) and per OSD update.
static void display_loop_immediate() {
	DisplayPlaneState st;
	int ret;

	while (!frm_eos) {
		int fb_id;
		bool osd_update;
		
		ret = pthread_mutex_lock(&video_mutex);
		assert(!ret);
		while (output_list->video_fb_id==0 && !osd_update_ready && !front_frame_ready) {
			pthread_cond_wait(&video_cond, &video_mutex);
			assert(!ret);
			if (output_list->video_fb_id == 0 && frm_eos) {
				ret = pthread_mutex_unlock(&video_mutex);
				assert(!ret);
				return;
			}
		}
		fb_id = output_list->video_fb_id;
		osd_update = osd_update_ready;
		const bool front_frame = front_frame_ready;
		front_frame_ready = false;
		FrameTiming timing = timing_for_display;
		timing_for_display.pts_us = 0;
		if (fb_id == 0) timing.pts_us = 0;

        uint64_t decoding_pts=fb_id != 0 ? output_list->decoding_pts : get_time_us();
		output_list->video_fb_id=0;
		osd_update_ready = false;
		ret = pthread_mutex_unlock(&video_mutex);
		assert(!ret);

		// create new video_request
		drmModeAtomicFree(output_list->video_request);
		output_list->video_request = drmModeAtomicAlloc();

		// Steady-state flips only update plane FB_IDs — no modeset is
		// needed, so commit with flags=0 (blocking, vsynced) instead of
		// ALLOW_MODESET, which permits heavier driver validation paths.
		const PlaneChange change = set_video_plane(st, fb_id, front_frame);
		uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK;
		if (change == PlaneChange::Flip)
			flags = disable_vsync ? DRM_MODE_ATOMIC_NONBLOCK : 0;
		else if (change == PlaneChange::Modeset)
			flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
		else if (front_frame && !osd_update)
			continue; // --front-buffer: commit only if the OSD changed

		set_osd_plane();
		// Only a frame with timing asks for the flip event: without the
		// timing SEI nothing changes here.
		FlipTiming *ft = NULL;
		if (timing.pts_us) {
			ft = flip_timing_slot(timing);
			flags |= DRM_MODE_PAGE_FLIP_EVENT;
		}
		int commit_ret = drmModeAtomicCommit(drm_fd, output_list->video_request, flags, ft);
		if (ft && commit_ret) ft->in_use = false;
		unlock_osd_plane();
		if (commit_ret)
			report_commit_error(commit_ret, flags);
		else
			video_frame_shown(fb_id);
		// A blocking commit has already flipped, so its event is waiting; a
		// NONBLOCK one (--disable-vsync) must not be waited for here -- its
		// event is picked up on a later pass, with its own timestamp.
		if (ft && !commit_ret)
			drain_flip_events((flags & DRM_MODE_ATOMIC_NONBLOCK) ? 0 : 50);
		else
			drain_flip_events(0);
		if (!front_buffer_mode) { // the frame thread publishes these in --front-buffer mode
			osd_publish_uint_fact("video.displayed_frame", NULL, 0, 1);
			uint64_t decode_and_handover_display_ms=(get_time_us()-decoding_pts)/1000;
			osd_publish_uint_fact("video.decode_and_handover_ms", NULL, 0, decode_and_handover_display_ms);
		}
	}
}

// The toolchain's kernel headers predate it (Linux 6.0).
#ifndef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
struct dma_buf_export_sync_file {
	__u32 flags;
	__s32 fd;
};
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE _IOWR(DMA_BUF_BASE, 2, struct dma_buf_export_sync_file)
#endif

// An already signalled fence, as a sync_file fd (-1 if the kernel has no
// way to export one): the fences a reader of an idle dma-buf waits for.
static int signalled_fence_fd() {
	int buf_fd = -1;
	if (!output_list->black_video_handle ||
	    drmPrimeHandleToFD(drm_fd, output_list->black_video_handle, DRM_CLOEXEC, &buf_fd))
		return -1;
	struct dma_buf_export_sync_file arg = {DMA_BUF_SYNC_READ, -1};
	const int ret = ioctl(buf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &arg);
	close(buf_fd);
	return ret ? -1 : arg.fd;
}

static void sleep_until_us(uint64_t t_us) {
	struct timespec ts = {(time_t)(t_us / 1000000), (long)(t_us % 1000000) * 1000};
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

// The paced flips commit from this thread. A NONBLOCK commit is written to
// the hardware by a kernel worker, an ordinary thread, which any real-time
// thread on its core holds off: on the AR9311's two busy cores it came too
// late for its vblank a few times every 10 s, even with a 4 ms lead; on the
// VRX Pro (RK3568) the frame-shm feed thread (FIFO 30), appending the P1's 9
// slices a picture to the decoder, held it off for up to 9 ms, 16 misses a
// minute, while two cores idled. A blocking commit returns right after the
// vblank, which the loop waits for anyway.
static const uint32_t kPacedFlipFlags = 0;

// --vsync-lock: one commit per refresh, vsync_lock.lead_us() before the
// vblank, with the newest frame and the OSD together (vsync_lock.h).
static void display_loop_paced() {
	DisplayPlaneState st;
	int ret;

	// The DVR re-encode reads each decoded frame, and the OSD it blends in,
	// on the GPU, and Panfrost marks every buffer of a GPU job as written,
	// so a flip of either waited for the GPU pass: a missed vblank about
	// every 1.5 s while recording, whatever the lead. Only the decoder
	// writes a decoded frame, and only the CPU the OSD (without
	// --live-colortrans, whose OSD the GPU does render), both done before
	// they are handed over, so those planes get an explicit, already
	// signalled fence, which makes the kernel skip the implicit ones.
	int in_fence = signalled_fence_fd();
	if (in_fence >= 0) {
		drmModeAtomicReq *probe = drmModeAtomicAlloc();
		if (set_drm_object_property(probe, &output_list->video_plane, "IN_FENCE_FD", in_fence) < 0) {
			close(in_fence);
			in_fence = -1;
		}
		drmModeAtomicFree(probe);
	}
	if (in_fence < 0)
		spdlog::warn("vsync lock: no signalled fence, flips wait for the GPU reading the frames and the OSD");

	while (!frm_eos) {
		uint32_t target_seq;
		uint64_t vblank_us;
		const uint64_t deadline_us = vsync_lock.next_deadline(get_time_us(), &target_seq, &vblank_us);
		sleep_until_us(deadline_us);
		const uint64_t woke_us = get_time_us();
		vsync_lock.tick(woke_us);

		// This vblank's frame: the newest one due by then (any older ones
		// missed theirs); one due later keeps waiting.
		const uint64_t due_by_us = vblank_us + (uint64_t)(vsync_lock.period_us() / 2);
		PacedFrame shown = {};
		ret = pthread_mutex_lock(&video_mutex);
		assert(!ret);
		while (paced_count) {
			const PacedFrame &f = paced_frames[paced_head];
			const uint64_t due = vsync_lock.due_us(f.capture_us);
			if (due > due_by_us)
				break;
			if (shown.fb_id)
				vsync_lock.frame_dropped();
			shown = f;
			paced_head = (paced_head + 1) % kPacedFrames;
			paced_count--;
		}
		const bool osd_update = osd_update_ready;
		osd_update_ready = false;
		ret = pthread_mutex_unlock(&video_mutex);
		assert(!ret);
		const int fb_id = shown.fb_id;
		const FrameTiming &timing = shown.timing;
		const uint64_t decoding_pts = shown.decoding_pts;

		if (fb_id == 0 && !osd_update) {
			// Nothing new for this vblank: still follow the vblanks.
			if (!vsync_lock.wait_vblank())
				usleep((useconds_t)vsync_lock.period_us()); // CRTC off
			continue;
		}

		drmModeAtomicFree(output_list->video_request);
		output_list->video_request = drmModeAtomicAlloc();
		// A modeset is blocking; any other commit is a flip (kPacedFlipFlags),
		// and its event says which vblank it made.
		const PlaneChange change = set_video_plane(st, fb_id, false);
		const uint32_t flags = DRM_MODE_PAGE_FLIP_EVENT |
			(change == PlaneChange::Modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : kPacedFlipFlags);
		if (fb_id != 0 && in_fence >= 0)
			set_drm_object_property(output_list->video_request, &output_list->video_plane,
			                        "IN_FENCE_FD", in_fence);
		if (enable_osd && !enable_live_colortrans && in_fence >= 0)
			set_drm_object_property(output_list->video_request, &output_list->osd_plane,
			                        "IN_FENCE_FD", in_fence);
		set_osd_plane();
		FlipTiming *ft = timing.pts_us ? flip_timing_slot(timing) : NULL;
		flip_seen = false;
		const uint64_t commit_us = get_time_us();
		int commit_ret = drmModeAtomicCommit(drm_fd, output_list->video_request, flags, ft);
		if (commit_ret) {
			if (ft) ft->in_use = false;
			unlock_osd_plane();
			report_commit_error(commit_ret, flags);
			continue;
		}
		drain_flip_events(50);
		unlock_osd_plane();
		video_frame_shown(fb_id);
		if (flip_seen) {
			vsync_lock.dump_vblank(flip_seq, flip_us, shown.capture_us);
			vsync_lock.vblank(flip_seq, flip_us);
			vsync_lock.commit_landed(target_seq, flip_seq, woke_us - deadline_us, commit_us - deadline_us);
		}
		if (fb_id != 0) {
			osd_publish_uint_fact("video.displayed_frame", NULL, 0, 1);
			osd_publish_uint_fact("video.decode_and_handover_ms", NULL, 0, (get_time_us() - decoding_pts) / 1000);
		}
	}
}

void *__DISPLAY_THREAD__(void *param)
{
	SchedulingHelper::set_thread_params_max_realtime("DISPLAY_THREAD",SchedulingHelper::PRIORITY_REALTIME_MID);
	pthread_setname_np(pthread_self(), "__DISPLAY");

	if (vsync_lock_mode)
		display_loop_paced();
	else
		display_loop_immediate();
	spdlog::info("Display thread done.");
	return nullptr;
}

// signal

int signal_flag = 0;
int return_value = 0;

// SIGTERM (S99pixelpilot stop: every poweroff and every restart) ends
// pixelpilot without the rest of the cleanup, killed by the signal (exit
// status 143, which pixelpilot.sh takes as "stop"), the refresh rate put
// back first. A recording in progress is finished before that, or its mp4
// stays fragmented and only some players open it: the handler wakes
// sigterm_thread through sigterm_pipe, which stops the recording and waits
// for it. A second SIGTERM, or one before that thread runs, ends it at once.
static int sigterm_pipe[2] = {-1, -1};
static constexpr int kSigtermFinishMs = 40000;   // above one file's longest finish (30 s)

static void sigterm_die()
{
	vsync_lock.reset_from_signal();
	signal(SIGTERM, SIG_DFL);
	raise(SIGTERM);
}

static void sigterm_handler(int)
{
	const int fd = sigterm_pipe[1];
	sigterm_pipe[1] = -1;
	if (fd >= 0) {
		const char c = 1;
		if (write(fd, &c, 1) == 1)
			return;
	}
	sigterm_die();
}

extern "C" void dvr_stop_all(void);

static bool dvr_recording_now()
{
	return receiver && (receiver->dvr_is_recording() || receiver->dvr_reenc_is_recording());
}

static void sigterm_thread()
{
	pthread_setname_np(pthread_self(), "sigterm");
	char c;
	while (read(sigterm_pipe[0], &c, 1) < 0 && errno == EINTR) {
	}
	if (dvr_enabled || dvr_recording_now()) {
		spdlog::info("SIGTERM: finishing the recording first");
		dvr_stop_all();
		const auto t0 = std::chrono::steady_clock::now();
		auto ms = [&t0] {
			return (long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
		};
		// A recorder starting just now shows up a tick later (dvr_tick, 50 ms).
		usleep(200 * 1000);
		while (dvr_recording_now() && ms() < kSigtermFinishMs)
			usleep(50 * 1000);
		if (dvr_recording_now())
			spdlog::warn("SIGTERM: the recording is still not finished after {} ms, ending anyway", ms());
		else
			spdlog::info("SIGTERM: recording finished in {} ms", ms());
	}
	// The log file is flushed on warnings and every 5 s: the signal would
	// take the rest with it.
	if (auto logger = spdlog::default_logger())
		logger->flush();
	sigterm_die();
}

void sig_handler(int signum)
{
	spdlog::info("Received signal {}", signum);
	signal_flag++;
	mavlink_thread_signal++;
	wfb_thread_signal++;
	osd_thread_signal++;
	// Both recordings are finalized when the receiver tears the pipeline down
	// (stop_receiving stops each recorder, writing its mp4 moov).
	if (frame_proc != NULL) {
		frame_proc->shutdown();
	}
	if (reencoder != NULL) {
		reencoder->shutdown();
	}
	return_value = signum;
}

// Base path (no extension) for the in-pipeline raw DVR recording. In BOTH mode
// the raw file carries a _raw suffix (the re-encode file gets _reenc); in RAW
// mode it uses the plain template. Evaluated at record-start time so a runtime
// mode change is reflected.
static std::string dvr_raw_next_base_path() {
	if (!dvr_template) return "";
	std::string tpl = dvr_template;
	if (dvr_mode == DVR_MODE_BOTH) {
		auto dot = tpl.rfind('.');
		if (dot != std::string::npos) tpl.insert(dot, "_raw");
		else tpl += "_raw";
	}
	return dvr_next_base_path(tpl.c_str(), dvr_filenames_with_sequence);
}

// Hand the receiver its DVR naming policy + split size (called once the receiver
// exists). Recording itself is toggled via receiver->dvr_request_recording().
static void dvr_configure_receiver() {
	if (receiver) receiver->set_dvr_config(dvr_max_file_size, dvr_raw_next_base_path);
}

// The receiver's in-pipeline recorder is the RAW path only; it must stay off in
// reencode-only mode (otherwise it would record a raw file too — and in non-BOTH
// mode collide on the un-suffixed template with the re-encode recorder).
static inline bool dvr_mode_has_raw() {
	return dvr_mode == DVR_MODE_RAW || dvr_mode == DVR_MODE_BOTH;
}
static inline bool dvr_mode_has_reenc() {
	return dvr_mode == DVR_MODE_REENCODE || dvr_mode == DVR_MODE_BOTH;
}

// The DVR re-encoder, its pictures going to the receiver's re-encode recorder,
// stamped with their frames' capture times (FrameProcessor).
static VideoEncoder *new_reencoder() {
	return new VideoEncoder(reenc_params, [](std::shared_ptr<std::vector<uint8_t>> nal, uint64_t ts_us) {
		if (dvr_enabled && receiver) receiver->dvr_reenc_push(nal, ts_us);
	});
}

// Base path (no extension) for the re-encode recording; _reenc suffix in BOTH.
static std::string dvr_reenc_next_base_path() {
	if (!dvr_template) return "";
	std::string tpl = dvr_template;
	if (dvr_mode == DVR_MODE_BOTH) {
		auto dot = tpl.rfind('.');
		if (dot != std::string::npos) tpl.insert(dot, "_reenc");
		else tpl += "_reenc";
	}
	return dvr_next_base_path(tpl.c_str(), dvr_filenames_with_sequence);
}

// Run by the receiver whenever the reenc recorder starts a file: force an IDR so
// the new mp4 opens on a keyframe, and re-arm the fail-fast latch so a fatal
// conversion error from an earlier recording doesn't kill the fresh one.
static void dvr_reenc_on_start() {
	if (reencoder) reencoder->request_idr();
	if (frame_proc) frame_proc->clear_fatal_error();
}

// Hand the receiver its re-encode naming policy, split size and output codec.
// Called whenever any of those change (codec/resolution/mode/max-size).
static void dvr_configure_reenc_receiver() {
	if (receiver)
		receiver->dvr_reenc_set_config(reenc_params.codec, dvr_max_file_size, dvr_reenc_next_base_path);
}

void sigusr1_handler(int signum) {
	spdlog::info("Received signal {}", signum);
	bool was_enabled = dvr_enabled;
	if (was_enabled) {
		// Stopping. Only flip atomics here — both recorders' GStreamer surgery is
		// done off the receiver's pull thread (request_recording stores intent).
		spdlog::info("DVR: stopping recording (SIGUSR1)");
		if (receiver) {
			receiver->dvr_request_recording(false);
			receiver->dvr_reenc_request_recording(false);
		}
		dvr_enabled = 0;
		osd_publish_bool_fact("dvr.recording", NULL, 0, false);
	} else {
		// Starting
		spdlog::info("DVR: starting recording (SIGUSR1, mode={})",
		             dvr_mode == DVR_MODE_RAW ? "raw" : dvr_mode == DVR_MODE_REENCODE ? "reencode" : "both");
		dvr_enabled = 1;
		osd_publish_bool_fact("dvr.recording", NULL, 0, true);
		if (receiver) {
			receiver->dvr_request_recording(dvr_mode_has_raw());
			receiver->dvr_reenc_request_recording(dvr_mode_has_reenc());
		}
		if (reencoder) reencoder->request_idr();
	}
}

void sigusr2_handler(int signum) {
    // Toggle the disable_vsync flag
    disable_vsync = disable_vsync ^ 1;

    // Open the file for writing
    std::ofstream outFile("/run/pixelpilot.msg");
    if (!outFile.is_open()) {
        spdlog::error("Error opening file!");
        return; // Exit the function if the file cannot be opened
    }

    // Write the formatted text to the file
    outFile << "disable_vsync: " << std::boolalpha << disable_vsync << std::endl;
    outFile.close();

    // Log the new state of disable_vsync
    spdlog::info("disable_vsync: {}", disable_vsync);
}

// Shutdown helper for the re-encode pipeline (frame pacer + encoder) teardown.
struct DvrShutdownCtx {
    FrameProcessor *p;
    VideoEncoder *e;
    pthread_t     tp, te;
};

static void *dvr_shutdown_worker(void *arg) {
    auto *ctx = static_cast<DvrShutdownCtx *>(arg);
    if (ctx->tp) pthread_join(ctx->tp, nullptr);
    if (ctx->te) pthread_join(ctx->te, nullptr);
    delete ctx->p;
    delete ctx->e;
    delete ctx;
    return nullptr;
}

// C-compatible interface for gsmenu: GS -> System -> Display -> Smoothness.
extern "C" {
    int vsync_lock_active(void) { return vsync_lock_mode; }
    void vsync_lock_set_smoothness(int level) {
        double quantile, max_margin_ms, extra_ms;
        VsyncLock::smoothness(level, &quantile, &max_margin_ms, &extra_ms);
        vsync_lock.set_spread(quantile, max_margin_ms, extra_ms);
    }
}

// C-compatible interface for gsmenu live control of the DVR.
extern "C" {
    void dvr_reenc_set_fps(int fps) {
        reenc_params.fps = fps;
        if (frame_proc) frame_proc->set_fps(fps);
        if (reencoder) reencoder->set_fps(fps);
        // Encoder reinit -> roll the re-encode file (new stream discontinuity).
        if (receiver) receiver->dvr_reenc_roll();
    }
    void dvr_reenc_set_osd(int enabled) {
        dvr_osd = (bool)enabled;
        if (!enabled && frame_proc)
            frame_proc->set_osd_blend(-1, 0, 0, 0);
    }

    void dvr_reenc_notify_colortrans(int enabled) {
        if (!frame_proc) return;
        if (enabled)
            frame_proc->set_color_correction(live_colortrans_gain, live_colortrans_offset);
        else
            frame_proc->set_color_correction_enabled(false);
    }
    int dvr_reenc_get_fps(void)     { return reenc_params.fps; }
    int dvr_reenc_get_bitrate(void) { return reenc_params.bitrate_kbps; }
    int dvr_reenc_get_osd(void)     { return (int)dvr_osd; }
    int dvr_reenc_get_codec(void)   { return (int)reenc_params.codec - 1; } // 0=h264, 1=h265
    int dvr_reenc_get_resolution(void) { return (int)reenc_params.resolution; } // 0=720p, 1=1080p

    int  dvr_get_mode(void)  { return (int)dvr_mode; }
    // Deprecated — use dvr_get_mode() instead
    int  dvr_reenc_is_reenc(void) { return dvr_mode != DVR_MODE_RAW; }

    void dvr_set_max_size(int mb) {
        dvr_max_file_size = (int64_t)mb * 1000000LL;
        if (receiver) {
            receiver->dvr_set_max_size(dvr_max_file_size);
            dvr_configure_reenc_receiver();  // pushes the new split size to the reenc branch
        }
        spdlog::info("DVR max file size set to {} MB", mb);
    }
    int dvr_get_max_size(void) { return (int)(dvr_max_file_size / 1000000LL); }

    void drm_set_video_scale(float factor) {
        if (output_list) {
            output_list->video_scale_factor = factor;
            modeset_apply_video_scale(drm_fd, output_list);
        }
    }

    void dvr_reenc_set_resolution(int idx) {
        reenc_params.resolution = (EncResolution)idx;
        if (frame_proc) frame_proc->set_resolution(reenc_params.resolution);
        // New frame dimensions can't be applied to an open mp4 track -> roll.
        if (receiver) receiver->dvr_reenc_roll();
    }

    void dvr_reenc_set_bitrate(int kbps) {
        reenc_params.bitrate_kbps = kbps;
        if (reencoder) reencoder->set_bitrate(kbps);
    }

    void dvr_reenc_set_codec(int idx) {
        VideoCodec vc = (idx == 1) ? VideoCodec::H265 : VideoCodec::H264;
        reenc_params.codec = vc;
        if (reencoder) reencoder->set_codec(vc);
        // New codec changes the appsrc caps of the reenc branch -> reconfigure + roll.
        dvr_configure_reenc_receiver();
        if (receiver) receiver->dvr_reenc_roll();
    }

    void dvr_start_all(void) {
        spdlog::info("DVR: starting recording (mode={})",
                     dvr_mode == DVR_MODE_RAW ? "raw" : dvr_mode == DVR_MODE_REENCODE ? "reencode" : "both");
        dvr_enabled = 1;
        osd_publish_bool_fact("dvr.recording", NULL, 0, true);
        if (receiver) {
            receiver->dvr_request_recording(dvr_mode_has_raw());
            receiver->dvr_reenc_request_recording(dvr_mode_has_reenc());
        }
        if (reencoder) reencoder->request_idr();
    }

    void dvr_stop_all(void) {
        spdlog::info("DVR: stopping recording");
        if (receiver) {
            receiver->dvr_request_recording(false);
            receiver->dvr_reenc_request_recording(false);
        }
        dvr_enabled = 0;
        osd_publish_bool_fact("dvr.recording", NULL, 0, false);
    }

    // Called from the FrameProcessor thread the first time a frame can't be
    // reliably converted (colour-correct/OSD-blend GPU or RGA copy/resize).
    // Stops only the reencode recording -- raw recording (if DVR_MODE_BOTH)
    // is a separate, unaffected path and keeps going -- and tells the user
    // via an OSD popup so they don't think they got a usable recording.
    void dvr_reenc_on_fatal_error(void) {
        spdlog::error("DVR reencode: unrecoverable frame conversion failure, stopping recording");
        if (receiver) receiver->dvr_reenc_request_recording(false);
        osd_publish_str_fact("osd.custom_message", NULL, 0,
                             "DVR reencode failed\nrecording stopped");
        // In DVR_MODE_BOTH, raw keeps recording independently and the
        // indicator should stay on. Otherwise reencode was the only thing
        // being recorded, so the "recording" indicator must reflect that
        // nothing is actually being recorded anymore -- leaving it on would
        // be exactly the misleading state this whole fail-fast design is
        // meant to avoid.
        if (dvr_mode != DVR_MODE_BOTH) {
            dvr_enabled = 0;
            osd_publish_bool_fact("dvr.recording", NULL, 0, false);
        }
    }

    // Switch DVR mode at runtime. Stops any active recording.
    // mode: 0=raw, 1=reencode, 2=both
    void dvr_set_mode(int mode) {
        DvrMode new_mode = (DvrMode)mode;
        if (new_mode == dvr_mode) return;

        // Stop any active recording
        dvr_stop_all();

        bool old_has_raw   = (dvr_mode == DVR_MODE_RAW || dvr_mode == DVR_MODE_BOTH);
        bool old_has_reenc = (dvr_mode == DVR_MODE_REENCODE || dvr_mode == DVR_MODE_BOTH);
        bool new_has_raw   = (new_mode == DVR_MODE_RAW || new_mode == DVR_MODE_BOTH);
        bool new_has_reenc = (new_mode == DVR_MODE_REENCODE || new_mode == DVR_MODE_BOTH);

        // Tear down encoder pipeline if no longer needed
        if (old_has_reenc && !new_has_reenc) {
            if (receiver) receiver->dvr_reenc_request_recording(false);
            FrameProcessor *p  = frame_proc;
            VideoEncoder   *e  = reencoder;
            pthread_t       tp = g_tid_fproc;
            pthread_t       te = g_tid_enc;
            frame_proc      = nullptr;
            reencoder       = nullptr;
            g_tid_fproc     = 0;
            g_tid_enc       = 0;
            if (p) p->shutdown();
            if (e) e->shutdown();
            auto *ctx = new DvrShutdownCtx{p, e, tp, te};
            pthread_t cleanup_tid;
            pthread_create(&cleanup_tid, NULL, dvr_shutdown_worker, ctx);
            pthread_detach(cleanup_tid);
        }

        // The raw recorder has no per-mode object to create/tear down: it lives
        // in the receiver's pipeline and only records while dvr_enabled (already
        // cleared by dvr_stop_all above). Its file naming picks up the new mode
        // (RAW vs BOTH's _raw suffix) from dvr_raw_next_base_path() at next start.
        (void)old_has_raw; (void)new_has_raw;

        // Create encoder pipeline if newly needed. The re-encoded NALs are muxed
        // (with Opus) by the receiver's reenc recorder, not a minimp4 Dvr.
        if (new_has_reenc && !reencoder && dvr_template) {
            reencoder = new_reencoder();
            pthread_create(&g_tid_enc, NULL, &VideoEncoder::__THREAD__, reencoder);
            frame_proc = new FrameProcessor(reencoder, reenc_params.fps, reenc_params.resolution, drm_fd,
                                           dvr_reenc_on_fatal_error);
            if (enable_live_colortrans)
                frame_proc->set_color_correction(live_colortrans_gain,
                                                live_colortrans_offset);
            pthread_create(&g_tid_fproc, NULL, &FrameProcessor::__THREAD__, frame_proc);
            dvr_configure_reenc_receiver();
            if (receiver) receiver->set_dvr_reenc_on_start(dvr_reenc_on_start);
        }

        dvr_mode = new_mode;
        spdlog::info("DVR mode set to {}", mode == 0 ? "raw" : mode == 1 ? "reencode" : "both");
    }

    // Deprecated wrapper for backward compatibility
    void dvr_reenc_set_mode(int enabled) {
        dvr_set_mode(enabled ? DVR_MODE_REENCODE : DVR_MODE_RAW);
    }
}

int decoder_stalled_count=0;
// pts_us is when the packet is fed, CLOCK_MONOTONIC microseconds, and
// unique per packet: it comes back out on the decoded frame, where it both
// measures decode + handover and finds the frame's timing SEI again.
#ifdef PIXELPILOT_V4L2
// Feeding and a decoder reinit (a codec switch, from the receiver's or the
// menu's thread) exclude each other; the frame thread is not involved.
static std::mutex v4l2_feed_mutex;

// flag: MPP's packet flags in the Rockchip build (slice mode), 0 here.
bool feed_packet_to_decoder(DecoderPacket *packet,void* data_p,int data_len,uint64_t pts_us,uint32_t flag = 0){
    (void)packet;
    (void)flag;
    std::lock_guard<std::mutex> lk(v4l2_feed_mutex);
    const uint64_t data_feed_begin = get_time_ms();
    const bool ok = v4l2_dec->feed((const uint8_t *)data_p, (size_t)data_len, pts_us, 100);
    const uint64_t elapsed = get_time_ms() - data_feed_begin;
    if (elapsed > 2)
        osd_publish_uint_fact("video.decoder_feed_time_ms", NULL, 0, elapsed);
    if (!ok) {
        decoder_stalled_count++;
        spdlog::warn("Cannot feed decoder, stalled {} ?", decoder_stalled_count);
    }
    return ok;
}
#else
// flag: MPP_PACKET_FLAG_* for this packet (slice mode's STREAM_START), 0 else.
bool feed_packet_to_decoder(DecoderPacket *packet,void* data_p,int data_len,uint64_t pts_us,uint32_t flag = 0){
    mpp_packet_set_data(packet, data_p);
    mpp_packet_set_size(packet, data_len);
    mpp_packet_set_pos(packet, data_p);
    mpp_packet_set_length(packet, data_len);
    mpp_packet_set_pts(packet,(RK_S64) pts_us);
    mpp_packet_set_flag(packet, flag);
    // Feed the data to mpp until either timeout (in which case the decoder might have stalled)
    // or success
    uint64_t data_feed_begin = get_time_ms();
    int ret=0;
    while (!signal_flag && MPP_OK != (ret = mpi.mpi->decode_put_packet(mpi.ctx, packet))) {
        uint64_t elapsed = get_time_ms() - data_feed_begin;
        osd_publish_uint_fact("video.decoder_feed_time_ms", NULL, 0, elapsed);
        if (elapsed > 100) {
            decoder_stalled_count++;
            spdlog::warn("Cannot feed decoder, stalled {} ?", decoder_stalled_count);
            return false;
        }
        usleep(2 * 1000);
    }
    return true;
}
#endif

// A recording must never take the live picture down with it. Below this much
// MemAvailable the BetaFPV VR04 (128 MB) starts reading its code back from the
// compressed rootfs and the whole box stalls (live video included, then the
// OOM killer); a recording that gets it there is stopped first. Boards with
// more memory never come near it.
static constexpr long kDvrMinMemAvailableKb = 16 * 1024;
static void dvr_memory_guard() {
	pthread_setname_np(pthread_self(), "dvr-mem-guard");
	int low = 0;
	for (;;) {
		sleep(1);
		const long kb = dvr_enabled ? mem_available_kb() : -1;
		if (kb < 0 || kb >= kDvrMinMemAvailableKb) {
			low = 0;
			continue;
		}
		if (++low < 2)   // two seconds in a row
			continue;
		low = 0;
		spdlog::warn("DVR: only {} MB of memory left, stopping the recording", kb / 1024);
		dvr_stop_all();
		osd_publish_str_fact("osd.custom_message", NULL, 0, "Low memory\nrecording stopped");
	}
}

// Runtime audio on/off for the OSD menu (System -> Receiver -> Audio).
extern "C" {
	int audio_get_enabled(void) {
		return (receiver && receiver->get_audio_enabled()) ? 1 : 0;
	}
	void audio_set_enabled(int enabled) {
		if (receiver) receiver->set_audio_enabled(enabled != 0);
	}
	void audio_set_device(const char* device) {
		if (receiver) receiver->set_audio_device(device ? device : "");
	}
	void audio_set_volume(int percent) {
		if (receiver) receiver->set_audio_volume(percent / 100.0);
	}
}

// ---------------------------------------------------------------------------
// Slice mode: a picture goes to the decoder as its slices arrive. Needs the
// RK3568 decoder's stream mode (the VRX Pro's rkvdec2 kernel patch and MPP's
// MPP_DEC_SET_STREAM_APPEND, both after fpvOS), a link that passes the air's
// slices on one by one (ar8030-transport-rx) and an encoder that cuts its
// pictures into slices. The receiver then hands out NALs instead of access
// units (GstRtpReceiver::set_nal_mode()); the first slice of a picture,
// behind its parameter sets, goes in as a packet flagged
// MPP_PACKET_FLAG_STREAM_START with the picture's slice count, each later
// slice by MPP_DEC_SET_STREAM_APPEND, and the decoder is done with the
// picture ~1.5 ms after its last slice instead of ~3.5 ms. MPP needs the
// slice count up front: it is learned from the pictures, which go in whole
// until three in a row have had the same count. Rockchip (MPP) only: the
// V4L2 build never streams.
// ---------------------------------------------------------------------------
static bool slices_enabled = true;                    // --no-slices
static std::atomic<bool> decoder_streams{false};      // the decoder takes pictures slice by slice

#ifdef PIXELPILOT_V4L2
static VideoCodec stream_codec = VideoCodec::H265;

static void reinit_v4l2_decoder(VideoCodec new_codec) {
    if (new_codec != VideoCodec::H264) new_codec = VideoCodec::H265;
    if (v4l2_dec->is_open() && v4l2_dec->codec() == new_codec) return;
    spdlog::info("Reinitializing V4L2 decoder: {} -> {}",
                 v4l2_dec->codec() == VideoCodec::H264 ? "H.264" : "H.265",
                 new_codec == VideoCodec::H264 ? "H.264" : "H.265");
    // Signal frame thread to release the lock, then acquire it
    mpp_reinit_pending.store(true, std::memory_order_release);
    pthread_mutex_lock(&mpp_reinit_mutex);
    {
        std::lock_guard<std::mutex> lk(v4l2_feed_mutex);
        forget_pending_frames();
        if (frame_proc) frame_proc->drain_decoder_refs();
        v4l2_dec->close();
        if (!v4l2_dec->open(new_codec))
            spdlog::error("V4L2 decoder: cannot reopen for {}", new_codec == VideoCodec::H264 ? "H.264" : "H.265");
    }
    mpp_reinit_pending.store(false, std::memory_order_release);
    pthread_mutex_unlock(&mpp_reinit_mutex);
}

void switch_pipeline_source(const char * source_type, const char * source_path) {
    if (strcmp(source_type, "file") == 0) {
        VideoCodec file_codec = receiver->switch_to_file_playback(source_path);
        reinit_v4l2_decoder(file_codec);
    } else if (strcmp(source_type, "stream") == 0) {
        receiver->switch_to_stream();
        reinit_v4l2_decoder(stream_codec);
    } else {
        spdlog::error("Unknown source type: {}", source_type);
    }
}
#else
static MppCodingType current_mpp_type = MPP_VIDEO_CodingHEVC;
static MppCodingType stream_mpp_type  = MPP_VIDEO_CodingHEVC;

static std::atomic<uint32_t> decoder_generation{0};   // one per decoder (re)init

// After each decoder init: can it take pictures slice by slice?
static void probe_decoder_streaming(MppCodingType type) {
	decoder_generation.fetch_add(1);
	decoder_streams.store(false);
#ifdef MPP_PACKET_FLAG_STREAM_START
	if (!slices_enabled || type != MPP_VIDEO_CodingHEVC)
		return;
	if (mpi.mpi->control(mpi.ctx, MPP_DEC_SET_STREAM_APPEND, NULL) != MPP_OK) {
		spdlog::info("slices: the decoder takes whole pictures only");
		return;
	}
	// The packets are then whole pictures or first slices, nothing to split:
	// MPP's own splitter would hold a first slice back for the rest.
	MppDecCfg cfg = NULL;
	mpp_dec_cfg_init(&cfg);
	if (mpi.mpi->control(mpi.ctx, MPP_DEC_GET_CFG, cfg) == MPP_OK &&
	    mpp_dec_cfg_set_u32(cfg, "base:split_parse", 0) == MPP_OK &&
	    mpi.mpi->control(mpi.ctx, MPP_DEC_SET_CFG, cfg) == MPP_OK) {
		decoder_streams.store(true);
		spdlog::info("slices: the decoder takes pictures slice by slice");
	} else {
		spdlog::warn("slices: could not turn MPP's frame splitter off, whole pictures only");
	}
	mpp_dec_cfg_deinit(cfg);
#else
	(void)type;
#endif
}

static void reinit_mpp_decoder(MppCodingType new_type) {
    if (new_type == current_mpp_type) return;
    spdlog::info("Reinitializing MPP decoder: {} -> {}",
                 current_mpp_type == MPP_VIDEO_CodingHEVC ? "H.265" : "H.264",
                 new_type == MPP_VIDEO_CodingHEVC ? "H.265" : "H.264");
    // Signal frame thread to release the lock, then acquire it
    mpp_reinit_pending.store(true, std::memory_order_release);
    mpi.mpi->reset(mpi.ctx);
    pthread_mutex_lock(&mpp_reinit_mutex);

    mpp_destroy(mpi.ctx);
    mpi.ctx = nullptr;
    mpi.mpi = nullptr;
    int ret = mpp_create(&mpi.ctx, &mpi.mpi);
    assert(!ret);
    set_mpp_decoding_parameters(mpi.mpi, mpi.ctx);
    ret = mpp_init(mpi.ctx, MPP_CTX_DEC, new_type);
    assert(!ret);
    set_mpp_decoding_parameters(mpi.mpi, mpi.ctx);
    int param = MPP_POLL_BLOCK;
    ret = mpi.mpi->control(mpi.ctx, MPP_SET_OUTPUT_BLOCK, &param);
    assert(!ret);
    current_mpp_type = new_type;
    probe_decoder_streaming(new_type);

    mpp_reinit_pending.store(false, std::memory_order_release);
    pthread_mutex_unlock(&mpp_reinit_mutex);
}

void switch_pipeline_source(const char * source_type, const char * source_path) {
    if (strcmp(source_type, "file") == 0) {
        VideoCodec file_codec = receiver->switch_to_file_playback(source_path);
        MppCodingType new_type = (file_codec == VideoCodec::H265)
            ? MPP_VIDEO_CodingHEVC : MPP_VIDEO_CodingAVC;
        reinit_mpp_decoder(new_type);
    } else if (strcmp(source_type, "stream") == 0) {
        receiver->switch_to_stream();
        reinit_mpp_decoder(stream_mpp_type);
    } else {
        spdlog::error("Unknown source type: {}", source_type);
    }
}
#endif

void fast_forward(double rate){ 
        receiver->fast_forward();
}

void fast_rewind(double rate){ 
        receiver->fast_rewind();
}

void skip_duration(int64_t skip_ms){
        receiver->skip_duration(skip_ms);
}

void normal_playback() { 
        receiver->normal_playback();
}

void pause_playback() {
        receiver->pause();
}

void resume_playback() {
        receiver->resume();
}

class CustomMsgManager {
public:
    CustomMsgManager(const char* fifoName, bool enabled) : fifoName(fifoName), fd(-1), enabled(enabled) {}

    int open_fifo() {
        if (!enabled) {
            return 0;
        }
        // Kill FIFO if already exists
        if (access(fifoName, F_OK) == 0) {
            unlink(fifoName);
        }

        if (mkfifo(fifoName, 0622) == -1) {
            spdlog::error("Failed to create FIFO {}: {}", fifoName,  strerror(errno));
            return -1;
        }

        // Change permissions to allow write for everyone
        if (chmod(fifoName, 0622) == -1) {
            spdlog::error("Failed to change permissions {}: {}", fifoName, strerror(errno));
            return -2;
        }

        // Open the FIFO for reading
        fd = open(fifoName, O_RDONLY | O_NONBLOCK);
        if (fd == -1) {
            spdlog::error("Failed to open FIFO {}: {}", fifoName, strerror(errno));
            return -3;
        }

        return 0;
    }

    void check_message() {
        if (!enabled) {
            return;
        } else if (fd == -1) {
            spdlog::error("FIFO is not initialized.");
            return; // Avoid reading if FIFO is not initialized
        }

        // fd is non-blocking
        char chunk[120];
        ssize_t bytes_read = read(fd, chunk, sizeof(chunk));
        if (bytes_read > 0) {
            buffer.append(chunk, bytes_read);
        }

        // Emit one fact per `\n`-terminated message. If the buffer grows past
        // MAX_MSG_LEN without a newline, flush it anyway so a stuck writer
        // cannot make us grow unboundedly.
        while (true) {
            size_t nl = buffer.find('\n');
            if (nl == std::string::npos) {
                if (buffer.size() >= MAX_MSG_LEN) {
                    publish_message(buffer);
                    buffer.clear();
                }
                break;
            }
            std::string msg = buffer.substr(0, nl);
            buffer.erase(0, nl + 1);
            if (!msg.empty()) {
                publish_message(msg);
            }
        }
    }

    // Unescape `\\n` -> literal newline so writers that cannot emit a raw
    // newline (eg shell `echo` without `-e`) can still build multi-line
    // messages.
    static std::string unescape_newlines(const std::string& in) {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] == '\\' && i + 1 < in.size() && in[i + 1] == 'n') {
                out.push_back('\n');
                ++i;
            } else {
                out.push_back(in[i]);
            }
        }
        return out;
    }

    void publish_message(const std::string& raw) {
        osd_tag tags[1];
        strcpy(tags[0].key, "file");
        strcpy(tags[0].val, fifoName);
        std::string msg = unescape_newlines(raw);
        osd_publish_str_fact("osd.custom_message", tags, 1, msg.c_str());
    }

    ~CustomMsgManager() {
        if (fd != -1) {
            close(fd);
        }
        unlink(fifoName);
    }

private:
    static constexpr size_t MAX_MSG_LEN = 512;

    const char* fifoName;
    int fd; // File descriptor for the FIFO
    bool enabled;
    std::string buffer; // accumulates partial reads until a `\n` is seen
};

void main_loop() {
    CustomMsgManager msg_manager(MSG_FIFO_NAME, osd_custom_message);

    if (msg_manager.open_fifo() != 0) {
        return;
    }

    while (!signal_flag) {
        // TODO: put gsmenu main loop here
        msg_manager.check_message();
		os_sensors.run();
		if (RXMODE == APFPV) {
    		wifi_monitor.run();
		}
        sleep(1);
    }
    return;
}

uint64_t first_frame_ms=0;
// Publish the active video codec as OSD facts: a human-readable string
// ("video.codec" = "h264"/"h265") for text widgets, and a numeric id
// ("video.codec_id" = 0/1) for IconSelectorWidget, which selects by number.
static void publish_codec_fact(VideoCodec c) {
	osd_publish_str_fact("video.codec", NULL, 0,
	                     (c == VideoCodec::H265) ? "h265" : "h264");
	osd_publish_uint_fact("video.codec_id", NULL, 0,
	                      (c == VideoCodec::H265) ? 1u : 0u);
}

// The packet's MPP pts: when it is fed, unique per packet. It comes back out
// on the decoded frame, where it finds the frame's timing again.
static uint64_t next_feed_pts() {
	static uint64_t last_pts_us = 0;
	uint64_t pts_us = get_time_us();
	if (pts_us <= last_pts_us) pts_us = last_pts_us + 1;
	last_pts_us = pts_us;
	return pts_us;
}

// feed_packet_to_decoder(), asking the air for a keyframe when the decoder
// keeps refusing packets.
static void feed_decoder(DecoderPacket *packet, void *data, int len, uint64_t pts_us, uint32_t flag) {
	static int stall_count = 0;
	static uint64_t last_stall_idr_ms = 0;
	if (!feed_packet_to_decoder(packet, data, len, pts_us, flag)) {
		stall_count++;
		uint64_t now = get_time_ms();
		if (stall_count >= 3 && (now - last_stall_idr_ms) > 500) {
			last_stall_idr_ms = now;
			stall_count = 0;
			idr_request_decoder_issue("decoder-feed-stall");
		}
	} else {
		stall_count = 0;
	}
}

#ifndef PIXELPILOT_V4L2
// Slice mode's picture assembly (see probe_decoder_streaming()), on the pull
// thread: one NAL at a time, start code included.
struct SliceFeed {
	std::vector<uint8_t> pic;    // for the next packet: parameter sets and SEIs, and the slices of a whole picture
	bool open = false;           // the picture's first slice has come
	bool streaming = false;      // it went in with STREAM_START
	bool ended = false;          // ... and has had its last append
	uint64_t pts = 0;
	int slices = 0;              // the picture's slices so far
	int announced = 0;           // the slice count it went in with
	uint32_t size = 0;           // its bytes so far
	bool have_timing = false;
	struct timing_sei_v1 timing;
	int slice_count = 0;         // learned slices per picture, 0 = not yet
	int candidate = 0, agree = 0;
	uint32_t generation = 0;
	// for the log
	unsigned n_streamed = 0, n_whole = 0, n_cut = 0, n_dropped = 0, n_refused = 0;
	uint64_t log_ms = 0;
};
static SliceFeed slice_feed;

static void slice_append(SliceFeed &s, const uint8_t *data, uint32_t len, bool last) {
#ifdef MPP_PACKET_FLAG_STREAM_START
	MppDecStreamAppend a;
	a.data = data;
	a.size = len;
	a.flags = last ? MPP_STREAM_APPEND_LAST : 0;
	a.pts = (RK_S64)s.pts;
	if (mpi.mpi->control(mpi.ctx, MPP_DEC_SET_STREAM_APPEND, &a) != MPP_OK)
		s.n_refused++;
#else
	(void)s; (void)data; (void)len; (void)last;
#endif
	if (last) {
		s.ended = true;
		if (s.have_timing)
			frame_timing_store(s.pts, s.timing, s.size, get_time_us());
	}
}

// The open picture is over: complete (its marker came) or not (the next
// picture started first: rx lost the rest of it).
static void slice_feed_end(DecoderPacket *packet, SliceFeed &s, bool complete) {
	if (!s.open)
		return;
	if (s.streaming) {
		if (!s.ended)
			slice_append(s, NULL, 0, true); // its rest is lost: the decoder ends it there
		if (!complete)
			s.n_cut++;
	} else if (complete) {
		s.pts = next_feed_pts();
		if (s.have_timing)
			frame_timing_store(s.pts, s.timing, s.size, s.pts);
		feed_decoder(packet, s.pic.data(), (int)s.pic.size(), s.pts, 0);
		s.n_whole++;
	} else {
		s.n_dropped++; // whole, but not all of it came: dropped, as rx drops a frame it did not get whole
	}
	if (complete) {
		if (s.slices == s.candidate) {
			if (s.agree < 3) s.agree++;
		} else {
			s.candidate = s.slices;
			s.agree = 1;
		}
		if (s.agree == 3 && s.slice_count != s.candidate) {
			s.slice_count = s.candidate;
			spdlog::info("slices: {} a picture{}", s.slice_count,
			             s.slice_count >= 2 && decoder_streams.load() ? ", fed as they come" : "");
		}
	}
	s.pic.clear();
	s.open = s.streaming = s.ended = s.have_timing = false;
	s.slices = 0;
	s.size = 0;
}

static void slice_feed_nal(DecoderPacket *packet, const uint8_t *nal, uint32_t len, bool au_end) {
	SliceFeed &s = slice_feed;
	const uint32_t gen = decoder_generation.load();
	if (s.generation != gen) { // a new decoder: start over
		s = SliceFeed();
		s.generation = gen;
	}
	const uint32_t sc = (len >= 4 && !nal[0] && !nal[1] && !nal[2] && nal[3] == 1) ? 4 :
	                    (len >= 3 && !nal[0] && !nal[1] && nal[2] == 1) ? 3 : 0;
	if (!sc || len < sc + 3)
		return;
	const uint8_t type = (nal[sc] >> 1) & 0x3f;
	const bool vcl = type <= 31;
	const bool first = vcl && (nal[sc + 2] & 0x80); // first_slice_segment_in_pic_flag
	// What only comes ahead of a picture's first slice (VPS, SPS, PPS, AUD,
	// prefix SEI, reserved) starts the next one.
	const bool starts_au = first || (type >= 32 && type <= 35) || type == 39 ||
	                       (type >= 41 && type <= 44) || (type >= 48 && type <= 55);
	if (s.open && starts_au)
		slice_feed_end(packet, s, false);

	if (!vcl) {
		struct timing_sei_v1 t;
		if ((type == 39 || type == 40) && timing_sei_parse_nal(nal, len, &t) &&
		    (t.flags & TIMING_SEI_FLAG_SYNC_VALID)) {
			s.timing = t;
			s.have_timing = true;
		}
		// The decoder reads only the slices of what is appended: a
		// streamed picture's suffix SEI stays here.
		if (!s.streaming) {
			s.pic.insert(s.pic.end(), nal, nal + len);
			s.size += len;
		}
		if (au_end)
			slice_feed_end(packet, s, true);
		return;
	}

	if (first) {
		s.open = true;
		s.slices = 0;
	} else if (!s.open) {
		return; // a slice of a picture whose start never came
	}
	s.slices++;
	s.size += len;
#ifdef MPP_PACKET_FLAG_STREAM_START
	if (first && !au_end && s.slice_count >= 2 && decoder_streams.load()) {
		s.pic.insert(s.pic.end(), nal, nal + len);
		s.pts = next_feed_pts();
		s.announced = s.slice_count;
		feed_decoder(packet, s.pic.data(), (int)s.pic.size(), s.pts,
		             MPP_PACKET_FLAG_STREAM_START | MPP_PACKET_STREAM_SLICES(s.announced));
		s.pic.clear();
		s.streaming = true;
		s.n_streamed++;
		return;
	}
#endif
	if (s.streaming) {
		// More slices than it went in with come too late for it.
		if (!s.ended)
			slice_append(s, nal, len, au_end || s.slices == s.announced);
	} else {
		s.pic.insert(s.pic.end(), nal, nal + len);
	}
	if (au_end)
		slice_feed_end(packet, s, true);

	const uint64_t now = get_time_ms();
	if (now - s.log_ms >= 10000) {
		if (s.log_ms)
			spdlog::info("slices: last 10 s {} pictures streamed, {} whole, {} cut short, {} dropped, "
			             "{} appends refused", s.n_streamed, s.n_whole, s.n_cut, s.n_dropped, s.n_refused);
		s.n_streamed = s.n_whole = s.n_cut = s.n_dropped = s.n_refused = 0;
		s.log_ms = now;
	}
}
#endif // !PIXELPILOT_V4L2

void read_gstreamerpipe_stream(DecoderPacket *packet, int gst_udp_port, const char *sock ,const VideoCodec& codec){
	if (sock) {
		receiver = std::make_unique<GstRtpReceiver>(sock, codec);
	} else {
		receiver = std::make_unique<GstRtpReceiver>(gst_udp_port, codec);
	}
	receiver->configure_audio(audio_enabled, audio_device, audio_pt, audio_volume / 100.0);
	if (frame_shm)
		receiver->set_frame_shm(frame_shm);
	if (frame_shm_audio)
		receiver->set_frame_shm_audio(frame_shm_audio);
	// Realign the MPP decoder whenever the receiver detects a mid-stream codec
	// switch and rebuilds its pipeline.
	receiver->set_codec_changed_callback([](VideoCodec c) {
#ifdef PIXELPILOT_V4L2
		stream_codec = c;
		::codec = c;
		reinit_v4l2_decoder(c);
#else
		MppCodingType t = (c == VideoCodec::H265) ? MPP_VIDEO_CodingHEVC : MPP_VIDEO_CodingAVC;
		stream_mpp_type = t;
		// Keep the global codec in sync so the decoder info-change handler
		// (init_buffer) hands the raw DVR the right codec and rolls its file.
		::codec = c;
		reinit_mpp_decoder(t);
#endif
		publish_codec_fact(c);
	});
	long long bytes_received = 0; 
	uint64_t period_start=0;
    auto cb=[&packet,/*&decoder_stalled_count,*/ &bytes_received, &period_start](std::shared_ptr<std::vector<uint8_t>> frame){
        // Let the gst pull thread run at quite high priority
        static bool first= true;
        if(first){
            SchedulingHelper::set_thread_params_max_realtime("GstPullThread",SchedulingHelper::PRIORITY_REALTIME_LOW);
            first= false;
        }
		bytes_received += frame->size();
#ifndef PIXELPILOT_V4L2
        if (receiver && receiver->nal_aligned()) {
            // Slice mode: one NAL. The byte count goes out once a picture,
            // as it does for whole ones (an OSD fact per NAL costs).
            static uint32_t au_bytes = 0;
            const bool au_end = GstRtpReceiver::last_buffer_au_end();
            au_bytes += frame->size();
            if (au_end) {
                osd_publish_uint_fact("gstreamer.received_bytes", NULL, 0, au_bytes);
                au_bytes = 0;
            }
            slice_feed_nal(packet, frame->data(), (uint32_t)frame->size(), au_end);
            return;
        }
#endif
		osd_publish_uint_fact("gstreamer.received_bytes", NULL, 0, frame->size());
        uint64_t pts_us = next_feed_pts();
        struct timing_sei_v1 sei;
        if (timing_sei_parse(frame->data(), (uint32_t)frame->size(), &sei) &&
            (sei.flags & TIMING_SEI_FLAG_SYNC_VALID))
            frame_timing_store(pts_us, sei, (uint32_t)frame->size(), pts_us);
        feed_decoder(packet, frame->data(), (int)frame->size(), pts_us, 0);
        // Raw DVR is no longer fed frame-by-frame here: the receiver records the
        // native stream (+ muxed Opus) in-pipeline via splitmuxsink.
    };
    // Hand the receiver its raw-DVR naming policy + split size, then mirror the
    // current record intent (e.g. --dvr-start autostart) before the pull thread
    // begins driving the record branch.
    dvr_configure_receiver();
    dvr_configure_reenc_receiver();
    if (receiver) {
        receiver->set_nal_mode(decoder_streams.load());
        receiver->set_dvr_reenc_on_start(dvr_reenc_on_start);
        receiver->dvr_request_recording(dvr_enabled != 0 && dvr_mode_has_raw());
        receiver->dvr_reenc_request_recording(dvr_enabled != 0 && dvr_mode_has_reenc());
    }
    receiver->start_receiving(cb);
    // In auto mode the global codec stays UNKNOWN through receiver construction
    // (that sentinel is how the receiver knows to auto-detect). Now that the
    // pipeline has resolved a codec, reflect it globally so DVR setup
    // (init_buffer) and the OSD use it. The MPP decoder was already initialized
    // for this codec in main(); a genuine mid-stream change is handled by the
    // codec-changed callback above.
    ::codec = receiver->get_active_codec();
    publish_codec_fact(::codec);
    main_loop();
    receiver->stop_receiving();
    spdlog::info("Feeding eos");
#ifdef PIXELPILOT_V4L2
    {
        std::lock_guard<std::mutex> lk(v4l2_feed_mutex);
        v4l2_dec->send_eos();
    }
#else
    mpp_packet_set_eos(packet);
    //mpp_packet_set_pos(packet, nal_buffer);
    mpp_packet_set_length(packet, 0);
    int ret=0;
    while (MPP_OK != (ret = mpi.mpi->decode_put_packet(mpi.ctx, packet))) {
        usleep(10000);
    }
#endif
};


#ifndef PIXELPILOT_V4L2
void set_control_verbose(MppApi * mpi,  MppCtx ctx,MpiCmd control,RK_U32 enable){
    RK_U32 res = mpi->control(ctx, control, &enable);
    if(res){
        spdlog::warn("Could not set control {} {}", static_cast<int>(control), enable);
        assert(false);
    }
}

void set_mpp_decoding_parameters(MppApi * mpi,  MppCtx ctx) {
    // config for runtime mode
    MppDecCfg cfg       = NULL;
    mpp_dec_cfg_init(&cfg);
    // get default config from decoder context
    int ret = mpi->control(ctx, MPP_DEC_GET_CFG, cfg);
    if (ret) {
        spdlog::warn("{} failed to get decoder cfg ret {}", ctx, ret);
        assert(false);
    }
    // split_parse is to enable mpp internal frame spliter when the input
    // packet is not aplited into frames.
    RK_U32 need_split   = 1;
    ret = mpp_dec_cfg_set_u32(cfg, "base:split_parse", need_split);
    if (ret) {
        spdlog::warn("{} failed to set split_parse ret {}", ctx, ret);
        assert(false);
    }
    ret = mpi->control(ctx, MPP_DEC_SET_CFG, cfg);
    if (ret) {
        spdlog::warn("{} failed to set cfg {} ret {}", ctx, cfg, ret);
        assert(false);
    }
	int mpp_split_mode =0;
    set_control_verbose(mpi,ctx,MPP_DEC_SET_PARSER_SPLIT_MODE, mpp_split_mode ? 0xffff : 0);
    set_control_verbose(mpi,ctx,MPP_DEC_SET_DISABLE_ERROR, 0xffff);
    set_control_verbose(mpi,ctx,MPP_DEC_SET_IMMEDIATE_OUT, 0xffff);
    set_control_verbose(mpi,ctx,MPP_DEC_SET_ENABLE_FAST_PLAY, 0xffff);
    //set_control_verbose(mpi,ctx,MPP_DEC_SET_ENABLE_DEINTERLACE, 0xffff);
    // Docu fast mode:
    // and improve the
    // parallelism of decoder hardware and software
    // we probably don't want that, since we don't need pipelining to hit our bitrate(s)
    int fast_mode = 0;
    set_control_verbose(mpi,ctx,MPP_DEC_SET_PARSER_FAST_MODE,fast_mode);
}
#endif

void printHelp() {
  printf(
    "\n\t\tPixelPilot FPV Decoder for Rockchip (%d.%d)\n"
    "\n"
    "  Usage:\n"
    "    pixelpilot [Arguments]\n"
    "\n"
    "  Arguments:\n"
    "    --config <configfile>  - Load pixelpilot config from file      (Default: /etc/pixelpilot.yaml)\n"
    "\n"
    "    -p <port>              - UDP port for RTP video stream         (Default: 5600)\n"
    "\n"
    "    --socket <socket>      - read data from socket\n"
    "    --frame-shm <name>     - live video from frame-shm ring <name> (ar8030-transport-rx -R)\n"
    "                             instead of RTP on the UDP port\n"
    "    --frame-shm-audio <name> - with --audio: the audio from frame-shm ring <name>\n"
    "                             (ar8030-transport-rx -A)\n"
    "\n"
    "    --mavlink-port <port>  - UDP port for mavlink telemetry        (Default: 14550)\n"
    "\n"
    "    --mavlink-dvr-on-arm   - Start recording when armed\n"
    "\n"
    "    --codec <codec>        - Video codec, should be the same as on VTX  (Default: h265 <h264|h265|auto>)\n"
    "\n"
    "    --audio                - Play Opus audio muxed into the RTP stream (same port, by payload type)\n"
    "\n"
    "    --audio-device <dev>   - Audio output: ALSA card id (e.g. rockchiphdmi) or device string (Default: system default)\n"
    "\n"
    "    --audio-pt <pt>        - RTP payload type carrying the Opus audio  (Default: 98)\n"
    "\n"
    "    --audio-volume <pct>   - Audio output volume in percent 0-100       (Default: 100)\n"
    "\n"
    "    --log-level <level>    - Log verbosity level, debug|info|warn|error (Default: info)\n"
    "\n"
    "    --log-file <path>      - Also log to <path> (rotated at 1MB, 3 files kept).\n"
    "                             Use \"none\" to disable file logging. (Default: /var/log/pixelpilot.log)\n"
    "\n"
    "    --osd                  - Enable OSD\n"
    "\n"
    "    --osd-config <file>    - Path to OSD configuration file\n"
    "\n"
    "    --osd-size <size>      - small, medium (default) or large: the OSD's text, icons and spacing,\n"
    "                             scaled together (GS > System Settings > Display > OSD Size)\n"
    "\n"
    "    --osd-refresh <rate>   - Defines the delay between osd refresh (Default: 1000 ms)\n"
    "\n"
    "    --osd-custom-message   - Enables the display of /run/pixelpilot.msg (beta feature, may be removed)\n"
    "\n"
    "    --dvr-template <path>  - Save the video feed (no osd) to the provided filename template.\n"
    "                             DVR is toggled by SIGUSR1 signal\n"
    "                             Supports placeholders %%Y - year, %%m - month, %%d - day,\n"
    "                             %%H - hour, %%M - minute, %%S - second. Ex: /media/DVR/%%Y-%%m-%%d_%%H-%%M-%%S.mp4\n"
    "\n"
    "    --dvr-sequenced-files  - Prepend a sequence number to the names of the dvr files\n"
    "\n"
    "    --dvr-start            - Start DVR immediately\n"
    "\n"
    "    --dvr-framerate <rate> - [DEPRECATED, ignored] DVR now uses the stream's own timestamps\n"
    "\n"
    "    --dvr-max-size <MB>    - Split DVR files at <MB> megabytes (Default: 4000, for VFAT)\n"
    "\n"
    "    --dvr-fmp4             - Save the video feed as a fragmented mp4\n"
    "\n"
    "    --dvr-mode <mode>      - DVR recording mode: raw, reencode, or both (Default: raw)\n"
    "\n"
    "    --dvr-reenc-codec <c>  - Re-encode codec: h264 or h265  (Default: h264)\n"
    "\n"
    "    --dvr-reenc-bitrate <k>- Re-encode bitrate in kbps       (Default: 8000)\n"
    "\n"
    "    --dvr-reenc-fps <fps>  - Re-encode output FPS            (Default: 30)\n"
    "\n"
    "    --dvr-reenc-resolution <r> - Re-encode resolution: 720p or 1080p (Default: 1080p)\n"
    "\n"
    "    --dvr-osd              - Blend the OSD into the DVR recording\n"
    "\n"
    "    --screen-mode <mode>   - Override default screen mode. <width>x<heigth>@<fps> ex: 1920x1080@120\n"
    "\n"
    "    --video-plane-id       - Override default drm plane used for video by plane-id\n"
	"\n"
	"    --video-scale <factor> - Scale video output size (0.5 =< factor <= 1.0) (Default: 1.0)\n"
    "\n"
    "    --osd-plane-id         - Override default drm plane used for osd by plane-id\n"
    "\n"
    "    --disable-vsync        - Disable VSYNC commits\n"
    "\n"
    "    --front-buffer         - Scan out one fixed buffer and RGA-copy each decoded frame\n"
    "                             into it: no wait for vblank, at the cost of tearing\n"
    "\n"
    "    --vsync-lock           - One paced page flip per refresh, and the refresh rate\n"
    "                             trimmed (kernel debugfs vsync_adjust or sysfs pclk_hz) so the frames arrive\n"
    "                             just before their flip: no judder, short constant wait\n"
    "\n"
    "    --vsync-lock-guard <ms> - How early the late frames should be ready (Default: 1.0)\n"
    "\n"
    "    --vsync-lock-smoothness <0-7> - How many late frames the latency target waits for:\n"
    "                             higher = fewer dropped frames, more latency (Default: 4;\n"
    "                             2 = the old behaviour, ~2.5x the drops for ~4 ms less;\n"
    "                             6, 7 = 5 plus a fixed 8 / 17 ms, nearly no late frames)\n"
    "\n"
    "    --vsync-lock-quantile <q> - Instead of the level's: share of the frames the target\n"
    "                             waits for, the later ones are dropped (0.9-0.9999)\n"
    "\n"
    "    --vsync-lock-window <s> - Over how many seconds of frames that share is taken (2-120,\n"
    "                             Default: 10); longer also covers rarer late frames\n"
    "\n"
    "    --vsync-lock-max-margin <ms> - Instead of the level's: most the target may wait beyond\n"
    "                             the median frame for the late ones (2-50)\n"
    "\n"
    "    --vsync-lock-slew <ppm> - Move the refresh-rate trim at most this far per refresh\n"
    "                             (0.1-100), for display paths a step upsets (P1 HD VRX: 1)\n"
    "\n"
    "    --vsync-lock-dump <path> - Write every frame's, vblank's and controller tick's timing\n"
    "                             to path (strftime template, e.g. /media/dvr/vsync_%%Y%%m%%d_%%H%%M%%S.txt)\n"
    "\n"
    "    --no-slices            - Feed the decoder whole pictures only, even where it could\n"
    "                             start on a picture's first slice (VRX Pro, sliced stream)\n"
    "\n"
    "    --disable-gregidr      - Disable last-hop probing and IDR requests\n"
    "\n"
    "    --live-colortrans      - Apply colortrans LUT to live display via DRM gamma\n"	
    "\n"
    "    --screen-mode-list     - Print the list of supported screen modes and exit.\n"
    "\n"
    "    --wfb-api-port         - Port of wfb-server for cli statistics. (Default: 8003)\n"
    "                             Use \"0\" to disable this stats\n"
    "\n"
    "    --wfb-api-host         - Host or IP of wfb-server for cli statistics. (Default: 127.0.0.1)\n"
    "\n"
    "    --developer            - Start the menu in developer mode: it also shows the\n"
    "                             developer-only settings, and the OSD the layout\n"
    "                             <name>-developer.json next to the --osd-config <name>.json\n"
    "                             if there is one (Enter 7x on System Settings -> Version\n"
    "                             switches it on from the menu)\n"
    "\n"
    "    --version              - Show program version\n"
    "\n", APP_VERSION_MAJOR, APP_VERSION_MINOR
  );
}

// main
#ifndef TEST

int main(int argc, char **argv)
{
	int ret;	
	int i, j;
	int mavlink_thread = 0;
	int print_modelist = 0;
	int dvr_autostart = 0;
	uint16_t wfb_port = 8003;
	const char *wfb_api_host = "127.0.0.1";
	uint16_t mode_width = 0;
	uint16_t mode_height = 0;
	uint32_t mode_vrefresh = 0;
	char * config_file_path = NULL;
	std::string osd_config_path;
	auto log_level = spdlog::level::info;
	std::string log_file_path = "/var/log/pixelpilot.log";
	bool debug_log_pattern = false;
	
    std::string pidFilePath = "/run/pixelpilot.pid";
    std::ofstream pidFile(pidFilePath);
    pidFile << getpid();
    pidFile.close();
	float video_scale_factor = 1.0;

	// Load console arguments
	__BeginParseConsoleArguments__(printHelp) 

	__OnArgument("-p") {
		listen_port = atoi(__ArgValue);
		continue;
	}
	
	__OnArgument("--socket") {
		unix_socket = const_cast<char*>(__ArgValue);
		continue;
	}

	__OnArgument("--frame-shm") {
		frame_shm = const_cast<char*>(__ArgValue);
		continue;
	}

	__OnArgument("--frame-shm-audio") {
		frame_shm_audio = const_cast<char*>(__ArgValue);
		continue;
	}

	__OnArgument("--config") {
		// Already handled above, just skip
		config_file_path = const_cast<char*>(__ArgValue);
		continue;
	}	

	__OnArgument("--codec") {
		char * codec_str = const_cast<char*>(__ArgValue);
		if (!strcmp(codec_str, "auto")) {
			// Sentinel: build for H.265 and let the receiver flip codec from the
			// RTP ingress if the stream turns out to be H.264.
			codec = VideoCodec::UNKNOWN;
			continue;
		}
		codec = video_codec(codec_str);
		if (codec == VideoCodec::UNKNOWN ) {
			fprintf(stderr, "unsupported video codec");
			return -1;
		}
		continue;
	}

	__OnArgument("--audio") {
		audio_enabled = true;
		continue;
	}

	__OnArgument("--audio-device") {
		audio_device = __ArgValue;
		continue;
	}

	__OnArgument("--audio-pt") {
		audio_pt = atoi(__ArgValue);
		continue;
	}

	__OnArgument("--audio-volume") {
		audio_volume = atoi(__ArgValue);
		continue;
	}

	__OnArgument("--dvr-start") {
		dvr_autostart = 1;
		continue;
	}

	__OnArgument("--dvr-template") {
		dvr_template = const_cast<char*>(__ArgValue);
		continue;
	}

	__OnArgument("--dvr-sequenced-files") {
		dvr_filenames_with_sequence = true;
		continue;
	}

	__OnArgument("--dvr-framerate") {
		// Deprecated: kept only so existing launch scripts don't error. The DVR
		// now muxes the native stream on its own timestamps (no fixed-framerate
		// re-stamping), so this value is ignored.
		video_framerate = atoi(__ArgValue);  // consume the value token
		spdlog::warn("--dvr-framerate is deprecated and ignored; the DVR uses the "
		             "stream's own timestamps. It will be removed in a future release.");
		continue;
	}

	__OnArgument("--dvr-max-size") {
		int mb = atoi(__ArgValue);
		if (mb <= 0) {
			fprintf(stderr, "invalid --dvr-max-size value\n");
			return -1;
		}
		dvr_max_file_size = (int64_t)mb * 1000000LL;
		continue;
	}

	__OnArgument("--dvr-fmp4") {
		mp4_fragmentation_mode = 1;
		continue;
	}

	__OnArgument("--dvr-mode") {
		const char *v = __ArgValue;
		if (!strcmp(v, "raw")) dvr_mode = DVR_MODE_RAW;
		else if (!strcmp(v, "reencode")) dvr_mode = DVR_MODE_REENCODE;
		else if (!strcmp(v, "both")) dvr_mode = DVR_MODE_BOTH;
		else {
			fprintf(stderr, "unsupported --dvr-mode (use raw, reencode, or both)\n");
			return -1;
		}
		continue;
	}

	__OnArgument("--dvr-reenc-codec") {
		VideoCodec c = video_codec(const_cast<char*>(__ArgValue));
		if (c == VideoCodec::UNKNOWN) {
			fprintf(stderr, "unsupported codec for --dvr-reenc-codec (use h264 or h265)\n");
			return -1;
		}
		reenc_params.codec = c;
		continue;
	}

	__OnArgument("--dvr-reenc-bitrate") {
		reenc_params.bitrate_kbps = atoi(__ArgValue);
		continue;
	}

	__OnArgument("--dvr-reenc-fps") {
		reenc_params.fps = atoi(__ArgValue);
		continue;
	}

	__OnArgument("--dvr-reenc-resolution") {
		const char *v = __ArgValue;
		if (!strcmp(v, "720p")) reenc_params.resolution = EncResolution::Res720p;
		else if (!strcmp(v, "1080p")) reenc_params.resolution = EncResolution::Res1080p;
		else {
			fprintf(stderr, "unsupported resolution for --dvr-reenc-resolution (use 720p or 1080p)\n");
			return -1;
		}
		continue;
	}

	__OnArgument("--dvr-osd") {
		dvr_osd = true;
		continue;
	}

	__OnArgument("--log-level") {
		std::string log_l = std::string(__ArgValue);
		if (log_l == "info") {
			log_level = spdlog::level::info;
		} else if (log_l == "debug"){
			log_level = spdlog::level::debug;
			debug_log_pattern = true;
		} else if (log_l == "warn"){
			log_level = spdlog::level::warn;
		} else if (log_l == "error"){
			log_level = spdlog::level::err;
		} else {
			fprintf(stderr, "invalid log level %s\n", log_l.c_str());
			printHelp();
			return -1;
		}
		continue;
	}

	__OnArgument("--log-file") {
		log_file_path = std::string(__ArgValue);
		continue;
	}

	__OnArgument("--mavlink-port") {
		mavlink_port = atoi(__ArgValue);
		continue;
	}

	__OnArgument("--mavlink-dvr-on-arm") {
		mavlink_dvr_on_arm = true;
		continue;
	}

	__OnArgument("--osd") {
		enable_osd = 1;
		mavlink_thread = 1;
		continue;
	}
	__OnArgument("--osd-config") {
		osd_config_path = std::string(__ArgValue);
		continue;
	}

	__OnArgument("--osd-size") {
		// The OSD isn't built yet: this just picks the size. A bad value (a
		// hand-edited /etc/default/pixelpilot) isn't worth losing the video over.
		const char* v = __ArgValue;
		if (!osd_set_size(v))
			fprintf(stderr, "--osd-size must be small, medium or large, not %s: using medium\n", v);
		continue;
	}
	__OnArgument("--osd-refresh") {
		refresh_frequency_ms = atoi(__ArgValue);
		continue;
	}

	__OnArgument("--osd-elements") {
		spdlog::warn("--osd-elements parameter is removed.");
		char* elements = const_cast<char*> (__ArgValue);
		continue;
	}

	__OnArgument("--osd-telem-lvl") {
		spdlog::warn("--osd-telem-lvl parameter is removed.");
		continue;
	}

	__OnArgument("--osd-custom-message") {
		osd_custom_message = true;
		continue;
	}

	__OnArgument("--screen-mode") {
		char* mode = const_cast<char*>(__ArgValue);
		mode_width = atoi(strtok(mode, "x"));
		mode_height = atoi(strtok(NULL, "@"));
		mode_vrefresh = atoi(strtok(NULL, "@"));
		continue;
	}

	__OnArgument("--disable-vsync") {
		disable_vsync = true;
		continue;
	}

	__OnArgument("--developer") {
		colmenu_set_developer(true);
		continue;
	}

	__OnArgument("--front-buffer") {
		front_buffer_mode = true;
		continue;
	}

	__OnArgument("--vsync-lock") {
		vsync_lock_mode = true;
		continue;
	}

	__OnArgument("--no-slices") {
		slices_enabled = false;
		continue;
	}

	__OnArgument("--vsync-lock-dump") {
		vsync_lock_dump = __ArgValue;
		continue;
	}

	__OnArgument("--vsync-lock-guard") {
		vsync_lock_guard_us = (unsigned)(atof(__ArgValue) * 1000);
		continue;
	}

	// __ArgValue takes the next argument each time: read it once.
	__OnArgument("--vsync-lock-smoothness") {
		const char *v = __ArgValue;
		const int l = atoi(v);
		if (l < 0 || l >= VsyncLock::kSmoothnessLevels || !isdigit((unsigned char)v[0])) {
			fprintf(stderr, "--vsync-lock-smoothness must be 0-%d, not %s\n", VsyncLock::kSmoothnessLevels - 1, v);
			printHelp();
			return -1;
		}
		vsync_lock_smoothness = l;
		continue;
	}

	__OnArgument("--vsync-lock-quantile") {
		const char *v = __ArgValue;
		const double q = atof(v);
		if (q < 0.9 || q > 0.9999) {
			fprintf(stderr, "--vsync-lock-quantile must be 0.9-0.9999, not %s\n", v);
			printHelp();
			return -1;
		}
		vsync_lock_quantile = q;
		continue;
	}

	__OnArgument("--vsync-lock-window") {
		const char *v = __ArgValue;
		const double w = atof(v);
		if (w < 2 || w > 120) {
			fprintf(stderr, "--vsync-lock-window must be 2-120 s, not %s\n", v);
			printHelp();
			return -1;
		}
		vsync_lock_window_s = w;
		continue;
	}

	__OnArgument("--vsync-lock-max-margin") {
		const char *v = __ArgValue;
		const double m = atof(v);
		if (m < 2 || m > 50) {
			fprintf(stderr, "--vsync-lock-max-margin must be 2-50 ms, not %s\n", v);
			printHelp();
			return -1;
		}
		vsync_lock_max_margin_ms = m;
		continue;
	}

	__OnArgument("--vsync-lock-slew") {
		const char *v = __ArgValue;
		const double r = atof(v);
		if (r < 0.1 || r > 100) {
			fprintf(stderr, "--vsync-lock-slew must be 0.1-100 ppm, not %s\n", v);
			printHelp();
			return -1;
		}
		vsync_lock_slew_ppm = r;
		continue;
	}

	__OnArgument("--disable-gregidr") {
		disable_gregidr = true;
		continue;
	}

	__OnArgument("--screen-mode-list") {
		print_modelist = 1;
		continue;
	}

	__OnArgument("--live-colortrans") {
		enable_live_colortrans = true;
		continue;
	}

	__OnArgument("--wfb-api-port") {
		wfb_port = atoi(__ArgValue);
		continue;
	}

	__OnArgument("--wfb-api-host") {
		wfb_api_host = const_cast<char *>(__ArgValue);
		continue;
	}

	__OnArgument("--version") {
		printf("PixelPilot Rockchip %d.%d\n", APP_VERSION_MAJOR, APP_VERSION_MINOR);
		return 0;
	}

	__OnArgument("--video-plane-id") {
		video_plane_id_override = atoi(__ArgValue);
		continue;
	}
	__OnArgument("--osd-plane-id") {
		osd_plane_id_override = atoi(__ArgValue);
		continue;
	}

	__OnArgument("--video-scale") {
    	video_scale_factor = atof(__ArgValue);
    	if (video_scale_factor < 0.5 || video_scale_factor > 1.0) {
        	fprintf(stderr, "Invalid video scale factor, should be (0.5 =< scale <= 1.0)\n");
        	return -1;
    	}
    	continue;
	}

	__EndParseConsoleArguments__

	// Give logs a durable home before anything else runs: the console sink
	// alone is useless once pixelpilot is launched as a backgrounded daemon
	// (start-stop-daemon -b), since nothing captures stdout in that case --
	// without a file sink, every spdlog:: call up to now was unrecoverable
	// for post-hoc field debugging. Keeps the console sink too, so
	// interactive SSH sessions still see live output.
	if (!log_file_path.empty() && log_file_path != "none") {
		try {
			auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
			auto file_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
				log_file_path, 1 * 1024 * 1024, 3);
			auto logger = std::make_shared<spdlog::logger>(
				"pixelpilot", spdlog::sinks_init_list{console_sink, file_sink});
			spdlog::set_default_logger(logger);
			// Neither extreme works for a daemon: never flushing means the
			// handful of lines written right before a crash/kill -- the
			// exact moment this log exists to capture -- can sit unflushed
			// forever, while flushing on every call would add I/O on the
			// FrameProcessor/decoder hot paths, which run on a tight
			// per-frame microsecond budget. Split it: anything warn or
			// worse (rare, and precisely the messages likely to precede a
			// crash) flushes immediately; everything else is flushed by a
			// lightweight background timer at most every 5s, so routine
			// info/debug output never lags far behind either.
			logger->flush_on(spdlog::level::warn);
			spdlog::flush_every(std::chrono::seconds(5));
		} catch (const spdlog::spdlog_ex &ex) {
			spdlog::warn("Could not open log file '{}' ({}); logging to console only",
			             log_file_path, ex.what());
		}
	}

	spdlog::set_level(log_level);
	if (debug_log_pattern) {
		spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [thread %t] [%s:%#] [%^%l%$] %v");
	}
	idr_set_enabled(!disable_gregidr);

	// (--dvr-framerate is no longer required for raw DVR: the splitmuxsink
	// recorder muxes the native stream on its own timestamps, so no fixed
	// framerate is needed. The flag is still accepted but ignored for raw.)

	printf("PixelPilot Rockchip %d.%d\n", APP_VERSION_MAJOR, APP_VERSION_MINOR);

	// Load yaml config
	try {

		// Set default config path if none specified
		if (config_file_path == NULL) {
			config_file_path = strdup(DEFAULT_CONFIG_PATH);
		}
        config = YAML::LoadFile(config_file_path);

		// GSMENU settings
		if (config["gsmenu"]) {
            if (config["gsmenu"]["enabled"]) {
                gsmenu_enabled = config["gsmenu"]["enabled"].as<bool>();
            }
		if (gsmenu_enabled && config["gsmenu"]["actions"]) {
			if (config["gsmenu"]["actions"]["air"]) {
				const YAML::Node& actionsNode = config["gsmenu"]["actions"]["air"];
				airactions_count = 0;
				
				for (YAML::const_iterator it = actionsNode.begin(); 
					it != actionsNode.end() && airactions_count < MAX_ACTIONS; 
					++it) {
					
					std::string label = (*it)["label"].as<std::string>();
					std::string cmd = (*it)["action"].as<std::string>();
					
					// Access the global array at the current index
					strncpy(airactions[airactions_count].label, label.c_str(), MAX_LABEL_LEN - 1);
					airactions[airactions_count].label[MAX_LABEL_LEN - 1] = '\0';
					
					strncpy(airactions[airactions_count].action, cmd.c_str(), MAX_ACTION_LEN - 1);
					airactions[airactions_count].action[MAX_ACTION_LEN - 1] = '\0';
					
					airactions_count++;
				}
				spdlog::debug("Parsed {} GS Actions", airactions_count);
			}
			if (config["gsmenu"]["actions"]["ground"]) {
				const YAML::Node& actionsNode = config["gsmenu"]["actions"]["ground"];
				gsactions_count = 0;
				
				for (YAML::const_iterator it = actionsNode.begin(); 
					it != actionsNode.end() && gsactions_count < MAX_ACTIONS; 
					++it) {
					
					std::string label = (*it)["label"].as<std::string>();
					std::string cmd = (*it)["action"].as<std::string>();
					
					// Access the global array at the current index
					strncpy(gsactions[gsactions_count].label, label.c_str(), MAX_LABEL_LEN - 1);
					gsactions[gsactions_count].label[MAX_LABEL_LEN - 1] = '\0';
					
					strncpy(gsactions[gsactions_count].action, cmd.c_str(), MAX_ACTION_LEN - 1);
					gsactions[gsactions_count].action[MAX_ACTION_LEN - 1] = '\0';
					
					gsactions_count++;
				}
				spdlog::debug("Parsed {} GS Actions", gsactions_count);
			}
		}
		}

		if (config["restream"] && config["restream"]["manual_ip"]) {
			std::string ip = config["restream"]["manual_ip"].as<std::string>();
			restream_set_pinned_ip(ip.c_str());
		}

		if (config["os_sensors"] && config["os_sensors"].IsMap()) {
			if (config["os_sensors"]["cpu"]) {
				auto cpu = config["os_sensors"]["cpu"];
				if(cpu.IsScalar() && cpu.as<std::string>() == "auto") {
					os_sensors.discoverCPU();
				} else {
					os_sensors.addCPU();
				}
			}
			if (config["os_sensors"]["power"]) {
				auto power = config["os_sensors"]["power"];
				if(power.IsScalar() && power.as<std::string>() == "auto") {
					os_sensors.discoverPower();
				} else {
					for (const auto& power_sensor : power) {
						std::string type = power_sensor["type"].as<std::string>();
						if (type == "iio") {
							std::string path = power_sensor["path"].as<std::string>();
							os_sensors.addIioVoltage(
								path,
								power_sensor["multiplier"] ? power_sensor["multiplier"].as<double>() : 1.0,
								power_sensor["offset_mv"] ? power_sensor["offset_mv"].as<int>() : 0,
								power_sensor["name"] ? power_sensor["name"].as<std::string>()
													 : std::filesystem::path(path).filename().string());
							continue;
						}
						// no hwmon_id: the first hwmon named <type>; name: the facts' sensor tag
						std::string hwmon_id = power_sensor["hwmon_id"]
						                     ? power_sensor["hwmon_id"].as<std::string>() : "";
						os_sensors.addPower(type, hwmon_id,
						                    power_sensor["name"] ? power_sensor["name"].as<std::string>() : "");
					}
				}
			}
			if (config["os_sensors"]["fan"]) {
				for (const auto& fan : config["os_sensors"]["fan"]) {
					std::string type = fan["type"] ? fan["type"].as<std::string>() : "pwm";
					if (type != "pwm" || !fan["device"]) {
						spdlog::error("os_sensors.fan: only `type: pwm` with a `device` is supported");
						continue;
					}
					std::string device = fan["device"].as<std::string>();
					os_sensors.addPwmFan(device,
					                     fan["channel"] ? fan["channel"].as<int>() : 0,
					                     fan["name"] ? fan["name"].as<std::string>() : device);
				}
			}
			if (config["os_sensors"]["temperature"]) {
				auto temperature = config["os_sensors"]["temperature"];
				if(temperature.IsScalar() && temperature.as<std::string>() == "auto") {
					os_sensors.discoverTemperature();
				} else {
					for (const auto& temp_sensor : temperature) {
						if (temp_sensor["type"] && temp_sensor["type"].as<std::string>() == "iio") {
							std::string path = temp_sensor["path"].as<std::string>();
							os_sensors.addIioTemperature(
								path,
								temp_sensor["multiplier"] ? temp_sensor["multiplier"].as<double>() : 1.0,
								temp_sensor["name"] ? temp_sensor["name"].as<std::string>()
								                    : std::filesystem::path(path).filename().string());
							continue;
						}
						std::string thermal_zone = temp_sensor["thermal_zone"].as<std::string>();
						os_sensors.addTemperature(thermal_zone);
					}
				}
			}
		} else {
			spdlog::error("Unexpected format of config file 'os_sensors'!");
		}

	} catch (const YAML::BadFile& e) {
		std::cout << "Configuration file " << config_file_path << " not found." << std::endl;
	} catch (const YAML::ParserException& e) {
		std::cerr << "Error parsing configuration: " << e.what() << std::endl;
	} catch (const YAML::Exception& e) {
		std::cerr << "Configuration error: " << e.what() << std::endl;
	}

	spdlog::info("disable_vsync: {}", disable_vsync);
	spdlog::info("front_buffer: {}", front_buffer_mode);
	if (vsync_lock_mode && (front_buffer_mode || disable_vsync)) {
		spdlog::warn("--vsync-lock needs vsynced page flips: off with --front-buffer or --disable-vsync");
		vsync_lock_mode = false;
	}
	spdlog::info("vsync_lock: {}", vsync_lock_mode);

	if (enable_osd == 0 ) {
		video_zpos = 4;
	}
	
#ifdef PIXELPILOT_V4L2
	if (front_buffer_mode) {
		spdlog::warn("--front-buffer needs a copy engine, not available here: page flips instead");
		front_buffer_mode = false;
	}
	stream_codec = codec == VideoCodec::H264 ? VideoCodec::H264 : VideoCodec::H265;
	// wave5's frames are I420; the planes are found by format, overlays
	// first (see MODESET_PREFER_OVERLAYS).
	const uint32_t video_format = DRM_FORMAT_YUV420;
	const int modeset_flags = MODESET_PREFER_OVERLAYS;
#else
	MppCodingType mpp_type = MPP_VIDEO_CodingHEVC;
	if(codec==VideoCodec::H264) {
		mpp_type = MPP_VIDEO_CodingAVC;
	}
	current_mpp_type = mpp_type;
	stream_mpp_type  = mpp_type;
	ret = mpp_check_support_format(MPP_CTX_DEC, mpp_type);
	assert(!ret);
	const uint32_t video_format = DRM_FORMAT_NV12;
	const int modeset_flags = 0;
#endif
	
	//////////////////////////////////  DRM SETUP
	ret = modeset_open(&drm_fd, "/dev/dri/card0");
	if (ret < 0) {
		spdlog::warn("modeset_open() =  {}", ret);
	}
	assert(drm_fd >= 0);
	if (print_modelist) {
		modeset_print_modes(drm_fd);
		close(drm_fd);
		return 0;
	}

	output_list = modeset_prepare(drm_fd, mode_width, mode_height, mode_vrefresh, video_plane_id_override, osd_plane_id_override, video_scale_factor, video_format, modeset_flags);
	if (!output_list) {
		fprintf(stderr,
				"cannot initialize display. Is display connected? Is --screen-mode correct?\n");
		return -2;
	}
	if (vsync_lock_mode) {
		const drmModeModeInfo &m = output_list->mode;
		double quantile, max_margin_ms, extra_ms;
		VsyncLock::smoothness(vsync_lock_smoothness, &quantile, &max_margin_ms, &extra_ms);
		if (vsync_lock_quantile > 0)
			quantile = vsync_lock_quantile;
		if (vsync_lock_max_margin_ms > 0)
			max_margin_ms = vsync_lock_max_margin_ms;
		vsync_lock.init(drm_fd, output_list->crtc_index, (double)m.htotal * m.vtotal * 1000.0 / m.clock,
		                m.clock, vsync_lock_guard_us, quantile, vsync_lock_window_s, max_margin_ms, extra_ms,
		                vsync_lock_slew_ppm);
		signal(SIGTERM, sigterm_handler);
		if (vsync_lock_dump)
			vsync_lock.open_dump(vsync_lock_dump);
	}

	// One consolidated line describing the session, so a log capturing only
	// the tail of a long run (or the support-data collector's truncation of
	// large logs) still tells you what configuration produced it.
	spdlog::info("PixelPilot {}.{} starting: codec={} display={}x{}@{} dvr-mode={} "
	             "dvr-reenc-codec={} dvr-reenc-res={} live-colortrans={} log-file={}",
	             APP_VERSION_MAJOR, APP_VERSION_MINOR,
	             codec == VideoCodec::H265 ? "h265" : codec == VideoCodec::H264 ? "h264" : "auto",
	             output_list->mode.hdisplay, output_list->mode.vdisplay, output_list->mode.vrefresh,
	             dvr_mode == DVR_MODE_RAW ? "raw" : dvr_mode == DVR_MODE_REENCODE ? "reencode" : "both",
	             reenc_params.codec == VideoCodec::H265 ? "h265" : "h264",
	             reenc_params.resolution == EncResolution::Res1080p ? "1080p" : "720p",
	             enable_live_colortrans, log_file_path.empty() ? "none" : log_file_path);

	// Backdrop shown on the video plane while no video is present, so the OSD's
	// straight-alpha pixels blend over black instead of an empty CRTC.
	if (modeset_create_black_video(drm_fd, output_list) < 0)
		spdlog::warn("no-video black backdrop unavailable; OSD may look solid until video starts");
	else
		modeset_show_backdrop(drm_fd, output_list);

	gamma_lut_controller_init(&lut_ctrl, drm_fd, output_list);

	if (enable_live_colortrans) {
		if (gamma_lut_enable(&lut_ctrl, live_colortrans_offset, live_colortrans_gain)) {
			spdlog::info("Gamma LUT enabled with offset={}, gain={}", live_colortrans_offset, live_colortrans_gain);
		}
	}
	
	////////////////////////////////// MPI SETUP
#ifdef PIXELPILOT_V4L2
	DecoderPacket packet = nullptr;
	v4l2_dec = new V4l2Decoder(drm_fd);
	if (!v4l2_dec->open(stream_codec)) {
		spdlog::error("No video decoder");
		return -3;
	}
#else
	MppPacket packet;

	uint8_t* nal_buffer = (uint8_t*)malloc(1024 * 1024);
	assert(nal_buffer);
	ret = mpp_packet_init(&packet, nal_buffer, READ_BUF_SIZE);
	assert(!ret);

	ret = mpp_create(&mpi.ctx, &mpi.mpi);
	assert(!ret);
    set_mpp_decoding_parameters(mpi.mpi,mpi.ctx);
	ret = mpp_init(mpi.ctx, MPP_CTX_DEC, mpp_type);
    assert(!ret);
    set_mpp_decoding_parameters(mpi.mpi,mpi.ctx);

	// blocked/wait read of frame in thread
	int param = MPP_POLL_BLOCK;
	ret = mpi.mpi->control(mpi.ctx, MPP_SET_OUTPUT_BLOCK, &param);
	assert(!ret);
	probe_decoder_streaming(mpp_type);
#endif


	////////////////////////////////// SIGNAL SETUP

	signal(SIGINT, sig_handler);
	signal(SIGPIPE, sig_handler);
	if (dvr_template) {
		signal(SIGUSR1, sigusr1_handler);
		std::thread(dvr_memory_guard).detach();
		if (pipe2(sigterm_pipe, O_CLOEXEC) == 0)
			std::thread(sigterm_thread).detach();
		else
			sigterm_pipe[0] = sigterm_pipe[1] = -1;
	}
	signal(SIGTERM, sigterm_handler);
	signal(SIGUSR2, sigusr2_handler);
 	//////////////////// THREADS SETUP
	
	ret = pthread_mutex_init(&video_mutex, NULL);
	assert(!ret);
	ret = pthread_cond_init(&video_cond, NULL);
	assert(!ret);

	pthread_t tid_frame, tid_display, tid_osd, tid_mavlink, tid_wfbcli;
	if (dvr_template != NULL) {
		bool has_reenc = (dvr_mode == DVR_MODE_REENCODE || dvr_mode == DVR_MODE_BOTH);

		// Neither recorder needs a muxer object here — both live inside the
		// receiver's pipeline (configured in read_gstreamerpipe_stream()). We only
		// spin up the MPP encoder + frame pacer that feed the reenc recorder; the
		// encoder output is pushed to the receiver via dvr_reenc_push().
		if (has_reenc) {
			reencoder = new_reencoder();
			ret = pthread_create(&g_tid_enc, NULL, &VideoEncoder::__THREAD__, reencoder);
			assert(!ret);
			frame_proc = new FrameProcessor(reencoder, reenc_params.fps, reenc_params.resolution, drm_fd,
			                               dvr_reenc_on_fatal_error);
			if (enable_live_colortrans) {
				frame_proc->set_color_correction(live_colortrans_gain,
				                                live_colortrans_offset);
				spdlog::info("Encoder color correction enabled: gain={} offset={}",
				             live_colortrans_gain, live_colortrans_offset);
			}
			ret = pthread_create(&g_tid_fproc, NULL, &FrameProcessor::__THREAD__, frame_proc);
			assert(!ret);
			// on_start hook is wired to the receiver in read_gstreamerpipe_stream(),
			// which is where the reenc recorder itself gets configured.
			spdlog::info("Re-encoding recorder: codec={} fps={} bitrate={}kbps",
			             reenc_params.codec == VideoCodec::H265 ? "h265" : "h264",
			             reenc_params.fps, reenc_params.bitrate_kbps);
		}

		if (dvr_autostart) {
			// Just set intent here; the receiver doesn't exist yet. Both recorders
			// are armed from dvr_enabled in read_gstreamerpipe_stream().
			spdlog::info("DVR: autostart (--dvr-start) recording (mode={})",
			             dvr_mode == DVR_MODE_RAW ? "raw" : dvr_mode == DVR_MODE_REENCODE ? "reencode" : "both");
			dvr_enabled = 1;
			osd_publish_bool_fact("dvr.recording", NULL, 0, true);
			if (reencoder) reencoder->request_idr();
		}
	}
	ret = pthread_create(&tid_frame, NULL, __FRAME_THREAD__, NULL);
	assert(!ret);
	ret = pthread_create(&tid_display, NULL, __DISPLAY_THREAD__, NULL);
	assert(!ret);
	if (enable_osd) {
		if (mavlink_thread) {
			ret = pthread_create(&tid_mavlink, NULL, __MAVLINK_THREAD__, &signal_flag);
			assert(!ret);
		}
		if (wfb_port) {
			wfb_thread_params *wfb_args = (wfb_thread_params *)malloc(sizeof *wfb_args);
			wfb_args->port = wfb_port;
			wfb_args->host = wfb_api_host;
			ret = pthread_create(&tid_wfbcli, NULL, __WFB_CLI_THREAD__, wfb_args);
			assert(!ret);
		}

		// The OSD thread loads the layout file itself (it is reloaded from the
		// editor too). `new`, not malloc: the struct holds a std::string.
		osd_thread_params *args = new osd_thread_params;
        args->fd = drm_fd;
        args->out = output_list;
		args->config_path = osd_config_path;
		ret = pthread_create(&tid_osd, NULL, __OSD_THREAD__, args);
		assert(!ret);
	}

	////////////////////////////////////////////// MAIN LOOP
    read_gstreamerpipe_stream((DecoderPacket *)packet, listen_port, unix_socket, codec);

	////////////////////////////////////////////// MPI CLEANUP

	ret = pthread_join(tid_frame, NULL);
	assert(!ret);
	
	ret = pthread_mutex_lock(&video_mutex);
	assert(!ret);	
	ret = pthread_cond_signal(&video_cond);
	assert(!ret);	
	ret = pthread_mutex_unlock(&video_mutex);
	assert(!ret);	

	ret = pthread_join(tid_display, NULL);
	assert(!ret);	
	if (vsync_lock_mode)
		vsync_lock.shutdown();
	
	ret = pthread_cond_destroy(&video_cond);
	assert(!ret);
	ret = pthread_mutex_destroy(&video_mutex);
	assert(!ret);

	if (mavlink_thread) {
		ret = pthread_join(tid_mavlink, NULL);
		assert(!ret);
        }
	if (enable_osd) {
		if (wfb_port) {
			ret = pthread_join(tid_wfbcli, NULL);
			assert(!ret);
		}
		ret = pthread_join(tid_osd, NULL);
		assert(!ret);
	}
	if (dvr_template != NULL) {
		if (g_tid_fproc) {
			ret = pthread_join(g_tid_fproc, NULL);
			assert(!ret);
		}
		if (g_tid_enc) {
			ret = pthread_join(g_tid_enc, NULL);
			assert(!ret);
		}
	}

#ifdef PIXELPILOT_V4L2
	// Freeing the frame buffers takes them off the video plane too.
	v4l2_dec->close();
	delete v4l2_dec;
	v4l2_dec = nullptr;
#else
	ret = mpi.mpi->reset(mpi.ctx);
	assert(!ret);

	if (mpi.frm_grp) {
		ret = mpp_buffer_group_put(mpi.frm_grp);
		assert(!ret);
		mpi.frm_grp = NULL;
		for (i=0; i<MAX_FRAMES; i++) {
			ret = drmModeRmFB(drm_fd, mpi.frame_to_drm[i].fb_id);
			assert(!ret);
			struct drm_mode_destroy_dumb dmdd;
			memset(&dmdd, 0, sizeof(dmdd));
			dmdd.handle = mpi.frame_to_drm[i].handle;
			do {
				ret = ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dmdd);
			} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
			assert(!ret);
		}
	}
		
	mpp_packet_deinit(&packet);
	mpp_destroy(mpi.ctx);
	free(nal_buffer);
#endif
	
	////////////////////////////////////////////// DRM CLEANUP
	restore_planes_zpos(drm_fd, output_list);
	drmModeSetCrtc(drm_fd,
			       output_list->saved_crtc->crtc_id,
			       output_list->saved_crtc->buffer_id,
			       output_list->saved_crtc->x,
			       output_list->saved_crtc->y,
			       &output_list->connector.id,
			       1,
			       &output_list->saved_crtc->mode);
	drmModeFreeCrtc(output_list->saved_crtc);
	drmModeAtomicFree(output_list->video_request);
	drmModeAtomicFree(output_list->osd_request);
	gamma_lut_cleanup(&lut_ctrl);
	modeset_cleanup(drm_fd, output_list);
	close(drm_fd);

    remove(pidFilePath.c_str());

	restore_stdin();
	return return_value;
}

#endif
