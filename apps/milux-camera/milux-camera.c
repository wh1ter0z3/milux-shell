// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-camera: fast native Wayland camera app for V4L2 cameras that deliver YUV420
 * (a hardware ISP); written on the Xiaomi Mi Pad 1 (mocha).
 *
 * Pure C + wayland-client (double-buffered wl_shm + xdg-shell + stb_truetype),
 * no GTK/SDL/Python, matching apps/mocha-radio for instant launch and low RSS.
 *
 * Fast preview path (~30 fps on Cortex-A15):
 *   - Zero memcpy per frame (blits directly from V4L2 MMAP buffer)
 *   - Precomputed sx_lut/sy_lut (no per-pixel 64-bit divisions)
 *   - Zoom (1x..4x), rear 180-deg correction, and front selfie mirror baked into LUTs
 *   - Optionally (MILUX_CAMERA_REAR_FLIP=1) the rear sensor gets hflip=1+vflip=1 so it emits the Bayer order
 *     the ISP expects (on mocha: IMX179 RGGB -> BGGR for ISP-B), then rotates 180 deg upright in the LUT.
 *
 * Device specifics come from /etc/milux-shell/device.conf (or the environment), see milux-device.h:
 *   MILUX_CAMERA_REAR, MILUX_CAMERA_FRONT    V4L2 capture node names (/sys/class/video4linux/X/name);
 *                                            unset: the first and second capture nodes
 *   MILUX_CAMERA_REAR_SENSOR                 sensor subdev name prefix (for MILUX_CAMERA_REAR_FLIP)
 *   MILUX_CAMERA_REAR_FLIP=1                 flip the rear sensor H+V (default 0)
 *   MILUX_CAMERA_LENS                        lens (VCM) subdev name prefix; unset: no autofocus
 *   MILUX_CAMERA_REAR_MAX, _FRONT_MAX        full still size "WxH"; unset: the largest size the node lists
 *   MILUX_CAMERA_FRONT_CROP_720P             "left,top,width,height" sensor crop for the 720p front preview
 *                                            (unset: no crop selection at all)
 *   MILUX_CAMERA_REAR_ROTATION, _FRONT_ROTATION   sensor mounting, degrees (default 90 and 270, like most
 *                                            portrait phones and tablets)
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <linux/videodev2.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "milux-device.h"
#include "milux-venc-proto.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>

#define MAX_BUFS 6	/* ISP queue (2) + compositor + encoder, with slack */
#define PREVIEW_W 1280
#define PREVIEW_H 720
/* fallback full still sizes when neither device.conf nor the driver tell (mocha's IMX179 / OV5693) */
#define REAR_MAX_W 3280
#define REAR_MAX_H 2464
#define FRONT_MAX_W 2592
#define FRONT_MAX_H 1944

/* ---------- device state ---------- */
enum { CAM_REAR = 0, CAM_FRONT = 1 };
enum { AF_IDLE = 0, AF_COARSE, AF_FINE, AF_LOCKED };

struct vbuf {
	void *ptr;
	size_t len;
};

static char dev_rear[64], dev_front[64], dev_vcm[64], dev_imx[64];
/* device.conf: sensor mounting (degrees), rear flip, full still sizes, front 720p crop */
static int rot_rear = 90, rot_front = 270, rear_flip;
static uint32_t max_w[2], max_h[2];
static int front_crop720[4], have_front_crop;
static int cur_cam = CAM_REAR;
static int max_res_still = 0; /* 0 = 720p fast, 1 = 5MP/8MP */
static int video_mode = 0;    /* 0 = PHOTO, 1 = VIDEO */
static int video_1080 = 0;    /* video: 1 = FHD 1920x1080 (the stream runs at 1080p in video mode), 0 = HD 1280x720 */
static int vfd = -1, vcm_fd = -1;
static struct vbuf vbufs[MAX_BUFS];
/* GPU preview: each V4L2 buffer exported as a dmabuf and shown by the compositor */
struct gpubuf {
	int fd;				/* exported dmabuf, -1 if none */
	struct wl_buffer *wb;		/* YUV420 wl_buffer on the dmabuf */
	int held;			/* attached; re-queued on wl_buffer.release */
};
static struct gpubuf gbufs[MAX_BUFS];
static int gpu_preview = 1;		/* 0 after a failed import: CPU blit */
static uint64_t last_ui_ms;
static void gpu_drop_buffers(void);
static int gpu_make_buffers(void);
static unsigned n_vbufs;
static int streaming;
static uint32_t cam_w = PREVIEW_W, cam_h = PREVIEW_H, cam_stride = PREVIEW_W;
static size_t cam_img_sz;
static int rear_bggr_flipped = 0;

/* continuous digital zoom (1.0x .. 4.0x, touch-draggable slider) */
#define ZOOM_MIN 1.0f
#define ZOOM_MAX 4.0f
static float zoom_val = 1.0f;
static int zoom_dragging = 0;
static int zoom_touch_id = -1;
static int ptr_down = 0;

/* autofocus state (rear AD5823 CDAF) */
static int af_state = AF_IDLE;
static int af_pos = 0;
static int af_best_pos = 400;
static double af_best_score = -1.0;
static int af_coarse_idx = 0;
static int af_fine_idx = 0;
static int af_fine_start = 0;
static int af_skip = 0;
static int af_fx = 0, af_fy = 0;
static uint64_t af_lock_until_ms = 0;
static int manual_focus = 0;	/* 1: the slider sets the lens, no AF / continuous AF */
/* continuous AF: watch the locked picture, refocus when it goes soft or the scene changes */
static double caf_ref_score = -1.0, caf_last_score = -1.0;
static int caf_ref_luma = -1, caf_soft = 0, caf_settle = 0;
static unsigned caf_tick = 0;
static uint64_t caf_hold_until_ms = 0;	/* after a tap: keep the tapped focus a while */
static uint64_t caf_locked_ms = 0;
static const int af_coarse_steps[] = { 0, 150, 300, 450, 600, 750, 900 };
#define AF_COARSE_N 7
#define AF_FINE_N 9

/* UI / toast / flash */
static uint64_t flash_until_ms = 0;
static uint64_t toast_until_ms = 0;
static char toast_msg[128];
static uint32_t frame_count = 0;
static uint64_t fps_t0_ms = 0;
static float cur_fps = 0.0f;
static int capture_pending = 0;

/* cached CPU copy of current frame (vb2 mmap is uncached/WC: memcpy 7.9ms vs byte read 38ms+) */
static uint8_t *cached_frame = NULL;
static size_t cached_frame_cap = 0;

/* background ffmpeg PID (photo JPEG) */
static pid_t enc_pid = -1;
static char enc_raw_path[256];
static char enc_out_name[128];

/* background MP4 video recording (non-blocking pthread pipe writer -> ffmpeg libx264 + AAC) */
static int rec_active = 0;
static int cached_bufs;		/* the camera buffers are CPU-cached (non-coherent) */
static pid_t rec_pid = -1;
static pid_t rec_venc_pid = -1;	/* milux-venc (hardware H.264) when used */
static int rec_hw = 0;
static int vbuf_requeue(unsigned idx);
/* hardware encoder fed with the capture dma-bufs (milux-venc -d): the GPU tiles them, no CPU copy */
static int rec_sock = -1;		/* SOCK_SEQPACKET to milux-venc */
static int rec_inflight = -1;		/* buffer index the encoder holds */
static uint8_t rec_hold[MAX_BUFS];	/* buffer is with the encoder: not back to the capture queue */
static int rec_thr_started;
static void rec_exposure_cap(int on);
static char last_media[512];		/* last photo/video (thumbnail tap opens it) */
static int rec_thumb_pending;
static void make_thumb(const uint8_t *yuv, uint32_t w, uint32_t h, uint32_t stride);
static void settings_save(void);
static int rec_fd = -1;
static uint64_t rec_start_ms = 0;
static char rec_out_name[128];
static pthread_t rec_thr;
static pthread_mutex_t rec_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rec_cv = PTHREAD_COND_INITIALIZER;
static uint8_t *rec_slot = NULL;
static size_t rec_slot_cap = 0, rec_slot_len = 0;
static int rec_has_frame = 0;
static volatile int rec_stop_flag = 0;
static uint32_t rec_w = 0, rec_h = 0, rec_stride = 0;

/* precomputed scaling LUTs */
static int *sx_lut = NULL, *sy_lut = NULL;
/* rotated preview (90/270): source x for each display row, source y for each display column */
static int *rx_lut = NULL, *ry_lut = NULL;
static int lut_rot = -1;
/* screen rotation from the compositor (wl_output transform), degrees */
static int disp_rot = 0;
static const char *save_rot_filter(void);
/* display position of the last tap-to-focus (for the focus box) */
static int af_disp_x = -1, af_disp_y = -1;
static int lut_dw = 0, lut_dh = 0;
static uint32_t lut_sw = 0, lut_sh = 0;
static float lut_zoom_val = -1.0f;
static int lut_cam = -1;

/* ---------- font ---------- */
static unsigned char *font_data;
static stbtt_fontinfo font_info;
static int font_ok;

static void font_init(void)
{
	const char *paths[] = {
		"/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
		"/usr/share/fonts/dejavu/DejaVuSans.ttf",
		"/usr/share/fonts/TTF/DejaVuSans.ttf",
		NULL
	};
	for (int i = 0; paths[i]; i++) {
		FILE *f = fopen(paths[i], "rb");
		if (!f) continue;
		fseek(f, 0, SEEK_END);
		long sz = ftell(f);
		fseek(f, 0, SEEK_SET);
		if (sz > 0 && sz < 4 * 1024 * 1024) {
			font_data = malloc(sz);
			if (font_data && fread(font_data, 1, sz, f) == (size_t)sz) {
				if (stbtt_InitFont(&font_info, font_data, 0)) {
					font_ok = 1;
					fclose(f);
					return;
				}
			}
			free(font_data);
			font_data = NULL;
		}
		fclose(f);
	}
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

static void show_toast(const char *msg, uint64_t ms)
{
	snprintf(toast_msg, sizeof(toast_msg), "%s", msg);
	toast_until_ms = now_ms() + ms;
}

/* ---------- sysfs V4L2 discovery ---------- */
static int is_capture_node(const char *dev)
{
	int fd = open(dev, O_RDWR | O_NONBLOCK);
	if (fd < 0) return 0;
	struct v4l2_capability cap = { 0 };
	int ok = ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0;
	close(fd);
	uint32_t c = ok && (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
	return ok && (c & V4L2_CAP_VIDEO_CAPTURE) && !(c & V4L2_CAP_VIDEO_M2M);
}

/* largest discrete YUV420 size the node lists, 0 if none */
static void node_max_size(const char *dev, uint32_t *w, uint32_t *h)
{
	*w = *h = 0;
	int fd = open(dev, O_RDWR | O_NONBLOCK);
	if (fd < 0) return;
	struct v4l2_frmsizeenum fs = { .pixel_format = V4L2_PIX_FMT_YUV420 };
	for (fs.index = 0; ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) == 0; fs.index++) {
		if (fs.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
			if (fs.discrete.width * fs.discrete.height > *w * *h) { *w = fs.discrete.width; *h = fs.discrete.height; }
		} else { *w = fs.stepwise.max_width; *h = fs.stepwise.max_height; break; }
	}
	close(fd);
}

static void load_device_conf(void)
{
	char b[64];
	rot_rear = ((milux_conf_int("MILUX_CAMERA_REAR_ROTATION", 90) % 360) + 360) % 360;
	rot_front = ((milux_conf_int("MILUX_CAMERA_FRONT_ROTATION", 270) % 360) + 360) % 360;
	rear_flip = milux_conf_int("MILUX_CAMERA_REAR_FLIP", 0) != 0;
	const char *mk[2] = { "MILUX_CAMERA_REAR_MAX", "MILUX_CAMERA_FRONT_MAX" };
	for (int i = 0; i < 2; i++)
		if (!milux_conf(mk[i], b, sizeof b) || sscanf(b, "%ux%u", &max_w[i], &max_h[i]) != 2) max_w[i] = max_h[i] = 0;
	have_front_crop = milux_conf("MILUX_CAMERA_FRONT_CROP_720P", b, sizeof b) &&
		sscanf(b, "%d,%d,%d,%d", &front_crop720[0], &front_crop720[1], &front_crop720[2], &front_crop720[3]) == 4;
}

static void discover_devices(void)
{
	char want_rear[128], want_front[128], want_lens[64], want_sensor[64];
	dev_rear[0] = dev_front[0] = dev_vcm[0] = dev_imx[0] = 0;
	load_device_conf();
	milux_conf("MILUX_CAMERA_REAR", want_rear, sizeof want_rear);
	milux_conf("MILUX_CAMERA_FRONT", want_front, sizeof want_front);
	milux_conf("MILUX_CAMERA_LENS", want_lens, sizeof want_lens);
	milux_conf("MILUX_CAMERA_REAR_SENSOR", want_sensor, sizeof want_sensor);
	DIR *d = opendir("/sys/class/video4linux");
	if (!d) return;
	struct dirent *e;
	int first = 1 << 30, second = 1 << 30;   /* the two lowest capture video nodes, for the generic fallback */
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[160], name[128] = "";
		snprintf(p, sizeof(p), "/sys/class/video4linux/%s/name", e->d_name);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		if (fgets(name, sizeof(name), f)) {
			size_t l = strlen(name);
			while (l && (name[l - 1] == '\n' || name[l - 1] == '\r')) name[--l] = 0;
		}
		fclose(f);
		if (want_rear[0] && !strcmp(name, want_rear))
			snprintf(dev_rear, sizeof(dev_rear), "/dev/%s", e->d_name);
		else if (want_front[0] && !strcmp(name, want_front))
			snprintf(dev_front, sizeof(dev_front), "/dev/%s", e->d_name);
		else if (want_lens[0] && !strncmp(name, want_lens, strlen(want_lens)))
			snprintf(dev_vcm, sizeof(dev_vcm), "/dev/%s", e->d_name);
		else if (want_sensor[0] && !strncmp(name, want_sensor, strlen(want_sensor)))
			snprintf(dev_imx, sizeof(dev_imx), "/dev/%s", e->d_name);
		else if (!want_rear[0] && !strncmp(e->d_name, "video", 5)) {
			char dev[64];
			int n = atoi(e->d_name + 5);
			snprintf(dev, sizeof dev, "/dev/%s", e->d_name);
			if (n < second && is_capture_node(dev)) {
				if (n < first) { second = first; first = n; }
				else second = n;
			}
		}
	}
	closedir(d);
	if (!want_rear[0] && first < (1 << 30)) snprintf(dev_rear, sizeof(dev_rear), "/dev/video%d", first);
	if (!want_front[0] && !want_rear[0] && second < (1 << 30)) snprintf(dev_front, sizeof(dev_front), "/dev/video%d", second);
	const char *devs[2] = { dev_rear, dev_front };
	uint32_t dw[2] = { REAR_MAX_W, FRONT_MAX_W }, dh[2] = { REAR_MAX_H, FRONT_MAX_H };
	for (int i = 0; i < 2; i++) {
		if (max_w[i]) continue;
		if (devs[i][0]) node_max_size(devs[i], &max_w[i], &max_h[i]);
		if (!max_w[i]) { max_w[i] = dw[i]; max_h[i] = dh[i]; }
	}
}

/* Flip the rear sensor H+V (180 deg) when device.conf asks for it (mocha: so the IMX179's native RGGB array
 * outputs true BGGR to ISP-B) */
static void set_imx179_bggr(int enable)
{
	rear_bggr_flipped = 0;
	if (!dev_imx[0] || !rear_flip) return;
	int fd = open(dev_imx, O_RDWR | O_CLOEXEC);
	if (fd < 0) return;
	struct v4l2_control c1 = { .id = V4L2_CID_HFLIP, .value = enable ? 1 : 0 };
	struct v4l2_control c2 = { .id = V4L2_CID_VFLIP, .value = enable ? 1 : 0 };
	if (ioctl(fd, VIDIOC_S_CTRL, &c1) == 0 && ioctl(fd, VIDIOC_S_CTRL, &c2) == 0)
		rear_bggr_flipped = enable ? 1 : 0;
	close(fd);
}

/* ---------- AD5823 VCM control ---------- */
static void vcm_open(void)
{
	if (vcm_fd >= 0 || !dev_vcm[0]) return;
	vcm_fd = open(dev_vcm, O_RDWR | O_CLOEXEC);
}

static void vcm_close(void)
{
	if (vcm_fd >= 0) {
		close(vcm_fd);
		vcm_fd = -1;
	}
}

static int vcm_set_pos(int pos)
{
	if (pos < 0) pos = 0;
	if (pos > 1023) pos = 1023;
	af_pos = pos;
	if (vcm_fd < 0) return -1;
	struct v4l2_control c = { .id = V4L2_CID_FOCUS_ABSOLUTE, .value = pos };
	return ioctl(vcm_fd, VIDIOC_S_CTRL, &c);
}

/* ---------- V4L2 helpers ---------- */
static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do { r = ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
	return r;
}

static void cam_stop(void)
{
	if (vfd >= 0 && streaming) {
		enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		xioctl(vfd, VIDIOC_STREAMOFF, &t);
		streaming = 0;
	}
	gpu_drop_buffers();
	for (unsigned i = 0; i < n_vbufs; i++) {
		if (vbufs[i].ptr && vbufs[i].ptr != MAP_FAILED)
			munmap(vbufs[i].ptr, vbufs[i].len);
		vbufs[i].ptr = NULL;
	}
	n_vbufs = 0;
	if (vfd >= 0) {
		close(vfd);
		vfd = -1;
	}
}

static int cam_busy;		/* inside cam_start: ignore input that arrives meanwhile */
static int cam_no_gpu;		/* full-res still: CPU frames only, keep GPU preview usable */
static int cam_start_inner(int cam, uint32_t req_w, uint32_t req_h);
static int cam_start(int cam, uint32_t req_w, uint32_t req_h);
/* the stream size for the current mode: 1080p for rear-camera video when chosen (the ISP does ~30 fps there and
 * MSENC encodes a 1080p frame in ~11 ms at 480 MHz); 720p otherwise (photo preview, front camera: one lane) */
static void mode_size(int cam, uint32_t *w, uint32_t *h)
{
	(void)cam;
	if (video_mode && video_1080) { *w = 1920; *h = 1080; }
	else { *w = PREVIEW_W; *h = PREVIEW_H; }
}
static int cam_start_mode(int cam)
{
	uint32_t w, h;
	mode_size(cam, &w, &h);
	return cam_start(cam, w, h);
}
static int cam_start(int cam, uint32_t req_w, uint32_t req_h)
{
	if (cam_busy)
		return -1;
	cam_busy = 1;
	int r = cam_start_inner(cam, req_w, req_h);
	cam_busy = 0;
	return r;
}

static int cam_start_inner(int cam, uint32_t req_w, uint32_t req_h)
{
	cam_stop();
	const char *path = (cam == CAM_FRONT) ? dev_front : dev_rear;
	if (!path[0]) {
		show_toast("Camera device missing", 2500);
		return -1;
	}

	/* Set IMX179 to BGGR before opening/starting stream */
	if (cam == CAM_REAR)
		set_imx179_bggr(1);

	vfd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (vfd < 0) {
		show_toast("Failed to open camera", 2500);
		return -1;
	}

	if (cam == CAM_FRONT && have_front_crop) {
		struct v4l2_selection sel = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.target = V4L2_SEL_TGT_CROP,
		};
		if ((req_w == 1280 && req_h == 720) || (req_w == 1920 && req_h == 1080)) {
			/* HD: the window binned 2:1; FHD: the same window through the sensor's scaler */
			sel.r.left = front_crop720[0]; sel.r.top = front_crop720[1];
			sel.r.width = front_crop720[2]; sel.r.height = front_crop720[3];
		} else {
			sel.r.left = 0; sel.r.top = 0;
			sel.r.width = max_w[CAM_FRONT]; sel.r.height = max_h[CAM_FRONT];
		}
		xioctl(vfd, VIDIOC_S_SELECTION, &sel);
	}

	struct v4l2_format fmt = { 0 };
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	fmt.fmt.pix.width = req_w;
	fmt.fmt.pix.height = req_h;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (xioctl(vfd, VIDIOC_S_FMT, &fmt) < 0) {
		show_toast("Set format failed", 2500);
		cam_stop();
		return -1;
	}
	cam_w = fmt.fmt.pix.width;
	cam_h = fmt.fmt.pix.height;
	cam_stride = fmt.fmt.pix.bytesperline ? fmt.fmt.pix.bytesperline : cam_w;
	cam_img_sz = fmt.fmt.pix.sizeimage;
	if (cam_img_sz < (size_t)cam_stride * cam_h * 3 / 2)
		cam_img_sz = (size_t)cam_stride * cam_h * 3 / 2;
	if (cam_img_sz > cached_frame_cap) {
		uint8_t *nf = realloc(cached_frame, cam_img_sz);
		if (nf) { cached_frame = nf; cached_frame_cap = cam_img_sz; }
	}

	struct v4l2_requestbuffers req = {
		.count = MAX_BUFS,
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = V4L2_MEMORY_MMAP,
		/* cached buffers: the CPU reads whole frames (recording, AF, photos); kernels
		 * without cache hints ignore the flag and give the uncached ones */
		.flags = V4L2_MEMORY_FLAG_NON_COHERENT,
	};
	if (xioctl(vfd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
		show_toast("REQBUFS failed", 2500);
		cam_stop();
		return -1;
	}
	n_vbufs = req.count;
	cached_bufs = !!(req.flags & V4L2_MEMORY_FLAG_NON_COHERENT);
	for (unsigned i = 0; i < n_vbufs; i++) {
		struct v4l2_buffer buf = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.memory = V4L2_MEMORY_MMAP,
			.index = i,
		};
		if (xioctl(vfd, VIDIOC_QUERYBUF, &buf) < 0) { cam_stop(); return -1; }
		vbufs[i].len = buf.length;
		vbufs[i].ptr = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, buf.m.offset);
		if (vbufs[i].ptr == MAP_FAILED) { cam_stop(); return -1; }
		if (xioctl(vfd, VIDIOC_QBUF, &buf) < 0) { cam_stop(); return -1; }
	}

	if (gpu_preview && !cam_no_gpu && gpu_make_buffers() < 0) {
		gpu_drop_buffers();
		gpu_preview = 0;
		fprintf(stderr, "milux-camera: GPU preview unavailable, using the CPU blit\n");
	}

	enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(vfd, VIDIOC_STREAMON, &t) < 0) {
		show_toast("STREAMON failed", 2500);
		cam_stop();
		return -1;
	}
	streaming = 1;
	cur_cam = cam;
	lut_cam = -1; /* rebuild LUT */
	frame_count = 0;
	fps_t0_ms = now_ms();
	if (cam == CAM_REAR) {
		vcm_open();
		vcm_set_pos(af_pos > 0 ? af_pos : 400);
	} else {
		vcm_close();
	}
	return 0;
}

static void af_start(int fx, int fy)
{
	if (cur_cam != CAM_REAR || vcm_fd < 0) return;
	af_fx = fx;
	af_fy = fy;
	af_state = AF_COARSE;
	af_coarse_idx = 0;
	af_best_score = -1.0;
	af_best_pos = 400;
	vcm_set_pos(af_coarse_steps[0]);
	af_skip = 3;
}

static double calc_sharpness(const uint8_t *yplane, int w, int h, int stride)
{
	int cx = af_fx > 0 ? af_fx : w / 2;
	int cy = af_fy > 0 ? af_fy : h / 2;
	int bw = w / 4, bh = h / 4;
	int x0 = cx - bw / 2, y0 = cy - bh / 2;
	if (x0 < 2) x0 = 2;
	if (y0 < 2) y0 = 2;
	if (x0 + bw >= w - 2) x0 = w - bw - 2;
	if (y0 + bh >= h - 2) y0 = h - bh - 2;
	double acc = 0.0;
	int cnt = 0;
	for (int y = y0; y < y0 + bh; y += 2) {
		const uint8_t *r = yplane + y * stride;
		for (int x = x0; x < x0 + bw; x += 2) {
			int lap = 4 * r[x] - r[x - 1] - r[x + 1] - r[x - stride] - r[x + stride];
			acc += (double)(lap * lap);
			cnt++;
		}
	}
	return cnt ? acc / cnt : 0.0;
}

static int focus_luma(const uint8_t *yplane, int w, int h, int stride)
{
	int cx = af_fx > 0 ? af_fx : w / 2;
	int cy = af_fy > 0 ? af_fy : h / 2;
	int bw = w / 4, bh = h / 4;
	int x0 = cx - bw / 2, y0 = cy - bh / 2;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x0 + bw > w) x0 = w - bw;
	if (y0 + bh > h) y0 = h - bh;
	long acc = 0, cnt = 0;
	for (int y = y0; y < y0 + bh; y += 8)
		for (int x = x0; x < x0 + bw; x += 8) { acc += yplane[y * stride + x]; cnt++; }
	return cnt ? (int)(acc / cnt) : 0;
}

/* every 10th frame while locked: is the picture still sharp, the scene the same? */
static int caf_wants_frame(void)
{
	return cur_cam == CAM_REAR && vcm_fd >= 0 && af_state == AF_LOCKED &&
	       !manual_focus && (caf_tick++ % 10) == 0;
}

static void af_start(int fx, int fy);
static void caf_feed_frame(const uint8_t *yplane)
{
	uint64_t t = now_ms();
	double sc = calc_sharpness(yplane, (int)cam_w, (int)cam_h, (int)cam_stride);
	int lu = focus_luma(yplane, (int)cam_w, (int)cam_h, (int)cam_stride);

	if (caf_ref_score < 0) {		/* first look after the lock */
		caf_ref_score = sc; caf_ref_luma = lu; caf_last_score = sc;
		caf_soft = caf_settle = 0;
		return;
	}
	int scene_moved = abs(lu - caf_ref_luma) > 20;
	int soft = sc < caf_ref_score * 0.55;
	caf_soft = (soft || scene_moved) ? caf_soft + 1 : 0;
	/* wait until the scene holds still (sharpness steady) before hunting */
	int steady = caf_last_score > 0 && fabs(sc - caf_last_score) < caf_last_score * 0.15;
	caf_settle = steady ? caf_settle + 1 : 0;
	caf_last_score = sc;

	if (caf_soft >= 3 && caf_settle >= 2 && t >= caf_hold_until_ms && t - caf_locked_ms > 1500) {
		caf_ref_score = -1.0;
		af_start(0, 0);			/* refocus the centre */
	}
}

static void af_feed_frame(const uint8_t *yplane)
{
	if (af_state != AF_COARSE && af_state != AF_FINE) return;
	if (af_skip > 0) { af_skip--; return; }

	double sc = calc_sharpness(yplane, (int)cam_w, (int)cam_h, (int)cam_stride);
	if (sc > af_best_score) {
		af_best_score = sc;
		af_best_pos = af_pos;
	}

	if (af_state == AF_COARSE) {
		af_coarse_idx++;
		if (af_coarse_idx < AF_COARSE_N) {
			vcm_set_pos(af_coarse_steps[af_coarse_idx]);
			af_skip = 2;
		} else {
			af_state = AF_FINE;
			af_fine_idx = 0;
			af_fine_start = af_best_pos - 100;
			if (af_fine_start < 0) af_fine_start = 0;
			if (af_fine_start > 820) af_fine_start = 820;
			af_best_score = -1.0;
			vcm_set_pos(af_fine_start);
			af_skip = 2;
		}
	} else {
		af_fine_idx++;
		if (af_fine_idx < AF_FINE_N) {
			vcm_set_pos(af_fine_start + af_fine_idx * 25);
			af_skip = 2;
		} else {
			vcm_set_pos(af_best_pos);
			af_state = AF_LOCKED;
			af_lock_until_ms = now_ms() + 1800;
			caf_locked_ms = now_ms();
			caf_ref_score = -1.0;		/* take the reference a few frames later */
			caf_tick = 1;
			char msg[64];
			snprintf(msg, sizeof(msg), "AF locked (%d)", af_best_pos);
			show_toast(msg, 1200);
		}
	}
}

/* ---------- video recording ---------- */
/*
 * Camera frames -> paced writer thread (exactly 30 fps: repeats the last
 * frame when the camera is late, skips when it is early, so the video stays
 * in step with the audio) -> pipe -> milux-venc (Tegra MSENC H.264) ->
 * ffmpeg (stream copy + AAC), or ffmpeg libx264 when the hardware encoder is
 * not available. The MP4 is fragmented: a killed recording keeps everything
 * up to the last 2 s fragment. Stopping never blocks the UI: the pipe is
 * closed and the children are reaped from the main loop (rec_poll()).
 */
#define REC_FPS 30
#define REC_MIN_FREE_START (200ULL << 20)	/* refuse to start below this */
#define REC_MIN_FREE_RUN (150ULL << 20)		/* stop and save below this */
#define REC_STALL_MS 3000			/* encoder not reading -> error */
#define REC_FINISH_TIMEOUT_MS 30000

enum { REC_IDLE = 0, REC_RUNNING, REC_FINISHING };
static int rec_state = REC_IDLE;
static volatile int rec_error;		/* writer: pipe broken or stalled */
static uint64_t rec_finish_start_ms, rec_last_space_check_ms;
static uint32_t rec_frames_written, rec_frames_dup;
static char rec_out_dir[256];
static int rec_no_audio;

static int in_path(const char *name)
{
	const char *path = getenv("PATH");
	char buf[512];

	if (!path || !*path)
		path = "/usr/local/bin:/usr/bin:/bin";
	while (*path) {
		const char *e = strchr(path, ':');
		size_t n = e ? (size_t)(e - path) : strlen(path);

		if (n && n + strlen(name) + 2 < sizeof(buf)) {
			memcpy(buf, path, n);
			snprintf(buf + n, sizeof(buf) - n, "/%s", name);
			if (access(buf, X_OK) == 0)
				return 1;
		}
		if (!e)
			break;
		path = e + 1;
	}
	return 0;
}

static unsigned long long free_bytes(const char *dir)
{
	struct statvfs sv;

	if (statvfs(dir, &sv) < 0)
		return ~0ULL;		/* unknown: don't block */
	return (unsigned long long)sv.f_bavail * sv.f_frsize;
}

/* dir/PREFIX_YYYYmmdd_HHMMSS[_n].ext that does not exist yet */
static void unique_name(char *name, size_t name_sz, const char *dir,
			const char *prefix, const char *ext)
{
	time_t t = time(NULL);
	struct tm tm;
	char base[64], path[512];

	localtime_r(&t, &tm);
	snprintf(base, sizeof(base), "%s_%04d%02d%02d_%02d%02d%02d", prefix,
		 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		 tm.tm_hour, tm.tm_min, tm.tm_sec);
	for (int i = 1; i < 1000; i++) {
		if (i == 1)
			snprintf(name, name_sz, "%s.%s", base, ext);
		else
			snprintf(name, name_sz, "%s_%d.%s", base, i, ext);
		snprintf(path, sizeof(path), "%s/%s", dir, name);
		if (access(path, F_OK) != 0)
			return;
	}
}

/* $HOME/<sub>/Camera, created if needed; 0 on success */
static int media_dir(char *out, size_t out_sz, const char *sub)
{
	const char *home = getenv("HOME");
	char p[256];

	if (!home)
		home = "/tmp";
	snprintf(p, sizeof(p), "%s/%s", home, sub);
	if (mkdir(p, 0755) < 0 && errno != EEXIST)
		return -1;
	snprintf(out, out_sz, "%s/%s/Camera", home, sub);
	if (mkdir(out, 0755) < 0 && errno != EEXIST)
		return -1;
	return 0;
}

/* children: default signals, no inherited camera fds beyond stdio */
static void child_setup(void)
{
	signal(SIGPIPE, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	setpgid(0, 0);
}

/* write n bytes to a non-blocking fd; gives up on stop or a long stall */
static int rec_write_frame(int fd, const uint8_t *p, size_t n)
{
	uint64_t stall_from = 0;

	while (n > 0) {
		ssize_t r = write(fd, p, n);

		if (r > 0) {
			p += r;
			n -= (size_t)r;
			stall_from = 0;
			continue;
		}
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 && errno != EAGAIN)
			return -1;			/* EPIPE: the encoder is gone */
		if (!stall_from)
			stall_from = now_ms();
		else if (now_ms() - stall_from > REC_STALL_MS)
			return -1;
		struct pollfd pf = { .fd = fd, .events = POLLOUT };
		poll(&pf, 1, 100);
		if (rec_stop_flag && now_ms() - stall_from > 500)
			return -1;
	}
	return 0;
}

static void *rec_writer_thread(void *arg)
{
	(void)arg;
	size_t local_cap = (size_t)rec_w * rec_h * 3 / 2;
	uint8_t *local = malloc(local_cap);
	int have = 0;
	uint64_t t0 = 0, tick = 0;

	if (!local) {
		rec_error = 1;
		return NULL;
	}
	for (;;) {
		pthread_mutex_lock(&rec_mtx);
		if (!have) {			/* wait for the first frame */
			while (!rec_has_frame && !rec_stop_flag)
				pthread_cond_wait(&rec_cv, &rec_mtx);
		} else {			/* wait for the next 1/30 s tick */
			uint64_t due = t0 + (tick * 1000) / REC_FPS;
			struct timespec ts;

			clock_gettime(CLOCK_REALTIME, &ts);
			int64_t wait_ms = (int64_t)due - (int64_t)now_ms();
			if (wait_ms > 0) {
				ts.tv_sec += wait_ms / 1000;
				ts.tv_nsec += (wait_ms % 1000) * 1000000L;
				if (ts.tv_nsec >= 1000000000L) {
					ts.tv_sec++;
					ts.tv_nsec -= 1000000000L;
				}
				while (!rec_stop_flag &&
				       pthread_cond_timedwait(&rec_cv, &rec_mtx, &ts) == 0 &&
				       now_ms() < due)
					;
			}
		}
		if (rec_stop_flag) {
			pthread_mutex_unlock(&rec_mtx);
			break;
		}
		int fresh = rec_has_frame;
		if (fresh) {
			uint32_t w = rec_w, h = rec_h, s = rec_stride;
			if (s == w) {
				size_t need = (size_t)w * h * 3 / 2;
				if (need > rec_slot_len) need = rec_slot_len;
				memcpy(local, rec_slot, need);
			} else {
				uint8_t *dst = local;
				for (uint32_t y = 0; y < h; y++) {
					memcpy(dst, rec_slot + (size_t)y * s, w);
					dst += w;
				}
				uint32_t cw = w / 2, ch = h / 2, cs = s / 2;
				const uint8_t *u = rec_slot + (size_t)s * h;
				const uint8_t *v = u + (size_t)cs * ch;
				for (uint32_t y = 0; y < ch; y++) { memcpy(dst, u + (size_t)y * cs, cw); dst += cw; }
				for (uint32_t y = 0; y < ch; y++) { memcpy(dst, v + (size_t)y * cs, cw); dst += cw; }
			}
			rec_has_frame = 0;
		}
		pthread_mutex_unlock(&rec_mtx);

		if (!have) {
			have = 1;
			t0 = now_ms();
			tick = 0;
		}
		if (!fresh)
			rec_frames_dup++;
		if (rec_write_frame(rec_fd, local, local_cap) < 0) {
			rec_error = 1;
			break;
		}
		rec_frames_written++;
		tick++;
		/* far behind (encoder slower than real time): skip ticks, keep the clock */
		uint64_t now = now_ms();
		if (now > t0 + (tick * 1000) / REC_FPS + 500)
			tick = ((now - t0) * REC_FPS) / 1000;
	}
	free(local);
	return NULL;
}

static void rec_feed_frame(const uint8_t *yuv, size_t len)
{
	if (rec_state != REC_RUNNING) return;
	if (pthread_mutex_trylock(&rec_mtx) != 0) return; /* never stall the preview */
	if (rec_slot && len > 0) {
		size_t cp = len < rec_slot_cap ? len : rec_slot_cap;
		memcpy(rec_slot, yuv, cp);
		rec_slot_len = cp;
		rec_has_frame = 1;
		pthread_cond_signal(&rec_cv);
	}
	pthread_mutex_unlock(&rec_mtx);
}

/*
 * Shorter shutter while recording: motion stays sharp in dim light (more
 * gain/noise instead). The kernel AE parameter is made writable for the
 * video group by a udev rule; without it this silently does nothing.
 */
#define AE_MAX_EXP_PARAM "/sys/module/tegra_video/parameters/isp_ae_max_exp_us"
#define REC_MAX_EXP_US 10000	/* 1/100 s */
static long rec_saved_max_exp = -1;

static long ae_max_exp_get(void)
{
	FILE *f = fopen(AE_MAX_EXP_PARAM, "r");
	long v = -1;

	if (!f)
		return -1;
	if (fscanf(f, "%ld", &v) != 1)
		v = -1;
	fclose(f);
	return v;
}

static void ae_max_exp_set(long v)
{
	FILE *f = fopen(AE_MAX_EXP_PARAM, "w");

	if (f) {
		fprintf(f, "%ld\n", v);
		fclose(f);
	}
}

static void rec_exposure_cap(int on)
{
	if (on) {
		rec_saved_max_exp = ae_max_exp_get();
		if (rec_saved_max_exp == REC_MAX_EXP_US)	/* left over from a crash */
			rec_saved_max_exp = 0;
		if (rec_saved_max_exp >= 0)
			ae_max_exp_set(REC_MAX_EXP_US);
	} else if (rec_saved_max_exp >= 0) {
		ae_max_exp_set(rec_saved_max_exp);
		rec_saved_max_exp = -1;
	}
}

/* the idle inhibitor (keeps the screen on while recording) lives with the Wayland code */
static void rec_idle_inhibit(int on);

/* argv prefix that blocks system sleep while the child runs (if available) */
static int sleep_inhibit_argv(const char **argv)
{
	if (!in_path("systemd-inhibit"))
		return 0;
	argv[0] = "systemd-inhibit";
	argv[1] = "--what=sleep:handle-lid-switch";
	argv[2] = "--who=Camera";
	argv[3] = "--why=Recording a video";
	argv[4] = "--mode=block";
	return 5;
}

static int audio_available(void)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	char p[256];

	if (getenv("PULSE_SERVER"))
		return 1;
	if (!rt)
		return 0;
	snprintf(p, sizeof(p), "%s/pulse/native", rt);
	return access(p, F_OK) == 0;
}

/* recording audio: timestamps from 0, then level control like a phone's: rumble below 80 Hz off, quiet speech
 * lifted up to +18 dB (dynaudnorm), peaks kept below 0 dB. The tablet's mics are quiet in a room (average about
 * -30 dB); with this ~-21 dB. ~6 % of one A15 core. */
#define REC_AUDIO_FILTER "asetpts=PTS-STARTPTS,highpass=f=80,dynaudnorm=f=150:g=15:m=8:p=0.9"
/* common ffmpeg output options: fragmented MP4 that survives a kill */
#define FFMPEG_MP4_OUT "-movflags", "+frag_keyframe+empty_moov+default_base_moof"

/*
 * Hardware path: raw I420 -> milux-venc -> ffmpeg (copy + AAC). The picture is
 * turned upright by the encoder (180 degrees, incl. the rear sensor's
 * mounting) or by MP4 rotation metadata (90/270). Returns 0 and consumes
 * pfd[0] on success; on failure pfd[0] is still open.
 */
/* send one message to milux-venc, with an fd attached when fd >= 0 */
static int venc_send(int type, unsigned idx, uint32_t stride, int fd)
{
	struct venc_msg m = { .type = (uint32_t)type, .idx = idx, .stride = stride };
	char cbuf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { &m, sizeof(m) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };

	if (rec_sock < 0)
		return -1;
	if (fd >= 0) {
		memset(cbuf, 0, sizeof(cbuf));
		mh.msg_control = cbuf;
		mh.msg_controllen = sizeof(cbuf);
		struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(c), &fd, sizeof(int));
	}
	return sendmsg(rec_sock, &mh, MSG_NOSIGNAL | MSG_DONTWAIT) == sizeof(m) ? 0 : -1;
}

/* the encoder's answers: buffers it is done with go back to the capture queue */
static void rec_sock_poll(void)
{
	struct venc_msg m;

	while (rec_sock >= 0 && recv(rec_sock, &m, sizeof(m), MSG_DONTWAIT) == sizeof(m)) {
		if (m.type != VENC_DONE || m.idx >= MAX_BUFS)
			continue;
		rec_hold[m.idx] = 0;
		if ((int)m.idx == rec_inflight)
			rec_inflight = -1;
		if (!gbufs[m.idx].held)
			vbuf_requeue(m.idx);
	}
}

/* hand every capture buffer to the encoder once (dma-buf + pitch) */
static int rec_send_buffers(void)
{
	for (unsigned i = 0; i < n_vbufs; i++) {
		int fd = gbufs[i].fd, own = 0;

		if (fd < 0) {
			struct v4l2_exportbuffer eb = {
				.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .index = i,
				.flags = O_RDONLY | O_CLOEXEC,
			};
			if (xioctl(vfd, VIDIOC_EXPBUF, &eb) < 0)
				return -1;
			fd = eb.fd;
			own = 1;
		}
		int err = venc_send(VENC_BUF, i, cam_stride, fd);
		if (own)
			close(fd);
		if (err < 0)
			return -1;
	}
	return 0;
}

/* give back what the encoder still holds (it is gone or finishing) */
static void rec_release_holds(void)
{
	for (unsigned i = 0; i < MAX_BUFS; i++) {
		if (!rec_hold[i])
			continue;
		rec_hold[i] = 0;
		if (i < n_vbufs && !gbufs[i].held)
			vbuf_requeue(i);
	}
	rec_inflight = -1;
}

/* sock >= 0: milux-venc -d on that socket (it answers READY or FAIL first), else raw frames on pfd */
static int rec_start_hw(int pfd[2], int sock, const char *size, const char *outpath)
{
	int mid[2];
	int rot_cw = (disp_rot + 90) % 360;	/* same convention as save_rot_filter() */
	int flip = (cur_cam == CAM_REAR && rear_bggr_flipped) ? 1 : 0;
	char rot[16], rate[32], fps[8];

	if (rot_cw == 180) {
		flip ^= 1;
		rot_cw = 0;
	}
	snprintf(rot, sizeof(rot), "%d", (360 - rot_cw) % 360);	/* counter-clockwise */
	snprintf(rate, sizeof(rate), "%d", rec_w * rec_h > 1280 * 720 ? 24000000 : 12000000);
	snprintf(fps, sizeof(fps), "%d", REC_FPS);

	if (pipe2(mid, O_CLOEXEC) < 0)
		return -1;

	pid_t vpid = fork();
	if (vpid == 0) {
		child_setup();
		dup2(sock >= 0 ? sock : pfd[0], 0);
		dup2(mid[1], 1);
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) { dup2(devnull, 2); close(devnull); }
		const char *argv[12] = { "milux-venc", "-s", size, "-r", fps, "-b", rate };
		int n = 7;
		if (sock >= 0) argv[n++] = "-d";
		if (flip) argv[n++] = "-f";
		argv[n] = NULL;
		execvp("milux-venc", (char *const *)argv);
		_exit(127);
	}
	if (vpid < 0) {
		close(mid[0]); close(mid[1]);
		return -1;
	}
	if (sock >= 0) {
		/* GPU, export and engine set up? Otherwise the caller falls back to the pipe */
		struct pollfd pf = { .fd = rec_sock, .events = POLLIN };
		struct venc_msg m = { 0 };
		if (poll(&pf, 1, 3000) != 1 || recv(rec_sock, &m, sizeof(m), 0) != sizeof(m) ||
		    m.type != VENC_READY || rec_send_buffers() < 0) {
			kill(vpid, SIGTERM);
			waitpid(vpid, NULL, 0);
			close(mid[0]); close(mid[1]);
			return -1;
		}
	}

	char setts[48];
	snprintf(setts, sizeof(setts), "setts=ts=N/(%d*TB)", REC_FPS);
	pid_t pid = fork();
	if (pid == 0) {
		child_setup();
		dup2(mid[0], 0);
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) { dup2(devnull, 1); dup2(devnull, 2); close(devnull); }
		const char *argv[64];
		int i = sleep_inhibit_argv(argv);
		const char *base[] = {
			"ffmpeg", "-y", "-loglevel", "error",
			"-display_rotation:v:0", rot,
			"-f", "h264", "-framerate", fps, "-i", "-",
			NULL };
		for (int k = 0; base[k]; k++) argv[i++] = base[k];
		if (!rec_no_audio) {
			const char *a[] = { "-f", "pulse", "-i", "default",
					    "-map", "0:v", "-map", "1:a",
					    "-af", REC_AUDIO_FILTER,
					    "-c:a", "aac", "-b:a", "96k", "-ac", "1",
					    "-shortest", NULL };
			for (int k = 0; a[k]; k++) argv[i++] = a[k];
		}
		/* raw H.264 has no timestamps: frame N at N/30 s */
		const char *v[] = { "-c:v", "copy", "-bsf:v", setts, FFMPEG_MP4_OUT, outpath, NULL };
		for (int k = 0; v[k]; k++) argv[i++] = v[k];
		argv[i] = NULL;
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	close(mid[0]);
	close(mid[1]);
	if (pid < 0) {
		kill(-vpid, SIGTERM);
		waitpid(vpid, NULL, 0);
		return -1;
	}
	close(pfd[0]);
	rec_venc_pid = vpid;
	rec_pid = pid;
	return 0;
}

/* CPU path: ffmpeg libx264 (zoom crop, rotation and flips as filters) */
static int rec_start_x264(int pfd[2], const char *size, const char *outpath, const char *vf)
{
	char fps[8];

	snprintf(fps, sizeof(fps), "%d", REC_FPS);
	pid_t pid = fork();
	if (pid == 0) {
		child_setup();
		dup2(pfd[0], 0);
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) { dup2(devnull, 1); dup2(devnull, 2); close(devnull); }
		const char *argv[80];
		int i = sleep_inhibit_argv(argv);
		const char *base[] = { "ffmpeg", "-y", "-loglevel", "error",
				       "-f", "rawvideo", "-pix_fmt", "yuv420p",
				       "-s", size, "-r", fps, "-i", "-", NULL };
		for (int k = 0; base[k]; k++) argv[i++] = base[k];
		if (!rec_no_audio) {
			const char *a[] = { "-f", "pulse", "-i", "default",
					    "-map", "0:v", "-map", "1:a",
					    "-af", REC_AUDIO_FILTER,
					    "-c:a", "aac", "-b:a", "96k", "-ac", "1",
					    "-shortest", NULL };
			for (int k = 0; a[k]; k++) argv[i++] = a[k];
		}
		if (vf[0]) { argv[i++] = "-vf"; argv[i++] = vf; }
		const char *v[] = { "-c:v", "libx264", "-preset", "ultrafast",
				    "-tune", "zerolatency", "-crf", "24", "-threads", "2",
				    FFMPEG_MP4_OUT, outpath, NULL };
		for (int k = 0; v[k]; k++) argv[i++] = v[k];
		argv[i] = NULL;
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	if (pid < 0)
		return -1;
	close(pfd[0]);
	rec_venc_pid = -1;
	rec_pid = pid;
	return 0;
}

static void rec_finish(int ok);

/* stop feeding; the encoders finish in the background (rec_poll) */
static void rec_stop(void)
{
	if (rec_state != REC_RUNNING) return;
	pthread_mutex_lock(&rec_mtx);
	rec_stop_flag = 1;
	pthread_cond_signal(&rec_cv);
	pthread_mutex_unlock(&rec_mtx);
	if (rec_thr_started)
		pthread_join(rec_thr, NULL);	/* bounded: the writer polls with timeouts */
	rec_thr_started = 0;
	if (rec_fd >= 0) { close(rec_fd); rec_fd = -1; }	/* EOF -> encoders finish */
	if (rec_sock >= 0) {
		/* the picture in the GPU's hands first, then the end */
		for (int i = 0; i < 20 && rec_inflight >= 0; i++) {
			struct pollfd pf = { .fd = rec_sock, .events = POLLIN };
			if (poll(&pf, 1, 10) > 0)
				rec_sock_poll();
		}
		venc_send(VENC_END, 0, 0, -1);
		close(rec_sock);
		rec_sock = -1;
		rec_release_holds();
	}
	rec_exposure_cap(0);
	rec_idle_inhibit(0);
	rec_active = 0;
	rec_state = REC_FINISHING;
	rec_finish_start_ms = now_ms();
	show_toast("Saving video...", REC_FINISH_TIMEOUT_MS);
}

static void rec_finish(int ok)
{
	char msg[200];

	settings_save();
	rec_state = REC_IDLE;
	rec_active = 0;
	if (ok) {
		snprintf(msg, sizeof(msg), "Saved %s%s", rec_out_name,
			 rec_no_audio ? " (no sound)" : "");
		show_toast(msg, 2600);
	} else {
		snprintf(msg, sizeof(msg), "Video may be incomplete: %s", rec_out_name);
		show_toast(msg, 4000);
	}
}

/*
 * Recording with the CPU preview keeps the main loop busy (copying and scaling frames for the
 * screen besides feeding the encoder); at the power budget's balanced CPU clock 1080p falls to
 * ~22 fps. mocha-powercap's launch boost (MILUX_BOOST_FIFO, 6 s per "boost") gives the CPU the
 * whole budget: renewed every 4 s while recording.
 */
static void rec_boost(void)
{
	static char fifo[PATH_MAX];
	static int looked;
	static uint64_t last;
	uint64_t t = now_ms();

	if (!looked) { looked = 1; if (!milux_conf("MILUX_BOOST_FIFO", fifo, sizeof fifo)) fifo[0] = 0; }
	if (!fifo[0] || t - last < 4000)
		return;
	last = t;
	int fd = open(fifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return;
	if (write(fd, "boost\n", 6) != 6) { /* full or gone: no boost this time */ }
	close(fd);
}

/* called every main-loop iteration */
static void rec_poll(void)
{
	int st;

	if (rec_state == REC_RUNNING) {
		int died = 0;

		if (!gpu_preview)
			rec_boost();

		if (rec_venc_pid > 0 && waitpid(rec_venc_pid, &st, WNOHANG) == rec_venc_pid) {
			rec_venc_pid = -1;
			died = 1;
		}
		if (rec_pid > 0 && waitpid(rec_pid, &st, WNOHANG) == rec_pid) {
			rec_pid = -1;
			died = 1;
		}
		uint64_t t = now_ms();
		if (t - rec_last_space_check_ms > 2000) {
			rec_last_space_check_ms = t;
			if (free_bytes(rec_out_dir) < REC_MIN_FREE_RUN) {
				rec_stop();
				show_toast("Storage almost full: recording stopped", 4000);
				return;
			}
		}
		if (died || rec_error) {
			rec_stop();
			show_toast(died ? "Recording stopped: the encoder exited"
					: "Recording stopped: the encoder stalled", 4000);
		}
		return;
	}
	if (rec_state != REC_FINISHING)
		return;

	static int venc_ok = 1, ff_ok = 1;
	if (rec_venc_pid > 0 && waitpid(rec_venc_pid, &st, WNOHANG) == rec_venc_pid) {
		venc_ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
		rec_venc_pid = -1;
	}
	if (rec_pid > 0 && waitpid(rec_pid, &st, WNOHANG) == rec_pid) {
		ff_ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
		rec_pid = -1;
	}
	if (rec_venc_pid <= 0 && rec_pid <= 0) {
		rec_finish(venc_ok && ff_ok && !rec_error);
		venc_ok = ff_ok = 1;
		return;
	}
	if (now_ms() - rec_finish_start_ms > REC_FINISH_TIMEOUT_MS) {
		/* fragments already on disk stay playable */
		if (rec_venc_pid > 0) kill(-rec_venc_pid, SIGKILL);
		if (rec_pid > 0) kill(-rec_pid, SIGTERM);
	}
}

/* exit path: finish any recording synchronously (bounded) */
static void rec_shutdown(void)
{
	rec_stop();
	for (int i = 0; i < 100 && rec_state == REC_FINISHING; i++) {
		rec_poll();
		usleep(50000);
	}
	if (rec_state == REC_FINISHING) {
		if (rec_venc_pid > 0) kill(-rec_venc_pid, SIGKILL);
		if (rec_pid > 0) kill(-rec_pid, SIGTERM);
	}
	rec_exposure_cap(0);
}

static void rec_start(void)
{
	char outpath[512];

	if (rec_state != REC_IDLE) {
		if (rec_state == REC_FINISHING)
			show_toast("Still saving the last video...", 1500);
		return;
	}
	if (!streaming) {
		show_toast("Camera not ready", 1500);
		return;
	}
	if (!in_path("ffmpeg")) {
		show_toast("Can't record: ffmpeg is not installed", 3000);
		return;
	}
	if (media_dir(rec_out_dir, sizeof(rec_out_dir), "Videos") < 0) {
		show_toast("Can't create ~/Videos/Camera", 3000);
		return;
	}
	if (free_bytes(rec_out_dir) < REC_MIN_FREE_START) {
		show_toast("Not enough free storage to record", 3000);
		return;
	}
	unique_name(rec_out_name, sizeof(rec_out_name), rec_out_dir, "VID", "mp4");
	snprintf(outpath, sizeof(outpath), "%s/%s", rec_out_dir, rec_out_name);

	size_t need = (size_t)cam_stride * cam_h * 3 / 2;
	if (need > rec_slot_cap) {
		uint8_t *ns = realloc(rec_slot, need);
		if (!ns) { show_toast("Out of memory", 2000); return; }
		rec_slot = ns;
		rec_slot_cap = need;
	}

	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC) < 0) { show_toast("Can't start recording", 2000); return; }
	fcntl(pfd[1], F_SETFL, fcntl(pfd[1], F_GETFL) | O_NONBLOCK);
	fcntl(pfd[1], F_SETPIPE_SZ, 1 << 20);

	rec_w = cam_w; rec_h = cam_h; rec_stride = cam_stride;
	rec_no_audio = !audio_available();
	char szbuf[32], vf[160] = "";
	snprintf(szbuf, sizeof(szbuf), "%ux%u", rec_w, rec_h);
	float z = zoom_val;
	int cw = ((int)(rec_w / z)) & ~1;
	int ch = ((int)(rec_h / z)) & ~1;
	int cx = ((int)rec_w - cw) / 2;
	int cy = ((int)rec_h - ch) / 2;
	if (cur_cam == CAM_REAR && rear_bggr_flipped && z > 1.01f)
		snprintf(vf, sizeof(vf), "hflip,vflip,crop=%d:%d:%d:%d,scale=%u:%u", cw, ch, cx, cy, rec_w, rec_h);
	else if (cur_cam == CAM_REAR && rear_bggr_flipped)
		snprintf(vf, sizeof(vf), "hflip,vflip");
	else if (z > 1.01f)
		snprintf(vf, sizeof(vf), "crop=%d:%d:%d:%d,scale=%u:%u", cw, ch, cx, cy, rec_w, rec_h);
	if (save_rot_filter()[0]) {
		size_t n = strlen(vf);
		snprintf(vf + n, sizeof(vf) - n, "%s%s", n ? "," : "", save_rot_filter());
	}

	rec_hw = 0;
	rec_inflight = -1;
	memset(rec_hold, 0, sizeof(rec_hold));
	int hw_ok = z <= 1.01f && rec_w % 16 == 0 && rec_w <= 1920 && rec_h <= 1088 &&
		    !getenv("MILUX_CAMERA_X264") && access("/dev/tegra-msenc", R_OK | W_OK) == 0 &&
		    in_path("milux-venc");
	if (hw_ok && !getenv("MILUX_CAMERA_NO_GPU_TILER")) {
		int sv[2];
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0) {
			rec_sock = sv[0];
			if (rec_start_hw(pfd, sv[1], szbuf, outpath) == 0)
				rec_hw = 2;
			close(sv[1]);
			if (rec_hw != 2) { close(rec_sock); rec_sock = -1; }
		}
	}
	if (rec_hw == 2) {
		close(pfd[0]);		/* no raw frames: the encoder reads the dma-bufs */
	} else if (hw_ok && rec_start_hw(pfd, -1, szbuf, outpath) == 0) {
		rec_hw = 1;
	} else if (rec_start_x264(pfd, szbuf, outpath, vf) < 0) {
		close(pfd[0]);
		close(pfd[1]);
		show_toast("Can't start the video encoder", 2500);
		return;
	}

	rec_has_frame = 0;
	rec_stop_flag = 0;
	rec_error = 0;
	rec_frames_written = rec_frames_dup = 0;
	rec_thr_started = 0;
	if (rec_hw == 2) {
		close(pfd[1]);		/* the encoder paces the stream itself */
		rec_fd = -1;
	} else {
		rec_fd = pfd[1];
		if (pthread_create(&rec_thr, NULL, rec_writer_thread, NULL) != 0) {
			close(rec_fd);
			rec_fd = -1;
			rec_state = REC_FINISHING;
			rec_finish_start_ms = now_ms();
			show_toast("Can't start recording", 2500);
			return;
		}
		rec_thr_started = 1;
	}
	rec_start_ms = now_ms();
	rec_last_space_check_ms = rec_start_ms;
	rec_state = REC_RUNNING;
	rec_active = 1;
	snprintf(last_media, sizeof(last_media), "%s", outpath);
	rec_thumb_pending = 1;
	rec_exposure_cap(1);
	rec_idle_inhibit(1);
	if (rec_no_audio)
		show_toast("No microphone: recording without sound", 2500);
}

/* ---------- photo saving (non-blocking ffmpeg) ---------- */
static void check_encoder(void)
{
	if (enc_pid <= 0) return;
	int st;
	pid_t r = waitpid(enc_pid, &st, WNOHANG);
	if (r == enc_pid) {
		unlink(enc_raw_path);
		enc_pid = -1;
		if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
			char msg[160];
			snprintf(msg, sizeof(msg), "Saved %s", enc_out_name);
			show_toast(msg, 2200);
		} else {
			show_toast("JPEG encode failed", 2500);
		}
	}
}

static void save_i420_to_jpeg(const uint8_t *data, size_t len, uint32_t w, uint32_t h, uint32_t stride)
{
	if (enc_pid > 0) {
		show_toast("Saving previous photo...", 1200);
		return;
	}
	char outdir[256], cachedir[256], pdir[256];
	const char *home = getenv("HOME");
	if (!home) home = "/tmp";
	if (media_dir(outdir, sizeof(outdir), "Pictures") < 0) {
		show_toast("Can't create ~/Pictures/Camera", 3000);
		return;
	}
	if (free_bytes(outdir) < (64ULL << 20)) {
		show_toast("Storage full: photo not saved", 3000);
		return;
	}
	snprintf(pdir, sizeof(pdir), "%s/.cache", home);
	mkdir(pdir, 0755);
	snprintf(cachedir, sizeof(cachedir), "%s/.cache/milux-camera", home);
	mkdir(cachedir, 0755);

	unique_name(enc_out_name, sizeof(enc_out_name), outdir, "IMG", "jpg");
	char outpath[512];
	snprintf(outpath, sizeof(outpath), "%s/%s", outdir, enc_out_name);
	snprintf(enc_raw_path, sizeof(enc_raw_path), "%s/cap-%d.yuv", cachedir, (int)getpid());

	FILE *f = fopen(enc_raw_path, "wb");
	if (!f) { show_toast("Can't write the photo", 2000); return; }
	size_t want = 0, wrote = 0;
	if (stride == w) {
		size_t need = (size_t)w * h * 3 / 2;
		if (need > len) need = len;
		want += need;
		wrote += fwrite(data, 1, need, f);
	} else {
		for (uint32_t y = 0; y < h; y++) {
			want += w;
			wrote += fwrite(data + (size_t)y * stride, 1, w, f);
		}
		uint32_t cw = w / 2, ch = h / 2, cs = stride / 2;
		const uint8_t *u = data + (size_t)stride * h;
		const uint8_t *v = u + (size_t)cs * ch;
		for (uint32_t y = 0; y < ch; y++) { want += cw; wrote += fwrite(u + (size_t)y * cs, 1, cw, f); }
		for (uint32_t y = 0; y < ch; y++) { want += cw; wrote += fwrite(v + (size_t)y * cs, 1, cw, f); }
	}
	if (fclose(f) != 0 || wrote != want) {
		unlink(enc_raw_path);
		show_toast("Storage error: photo not saved", 3000);
		return;
	}

	char szbuf[32], vf[160] = "";
	snprintf(szbuf, sizeof(szbuf), "%ux%u", w, h);
	float z = zoom_val;
	int cw = ((int)(w / z)) & ~1;
	int ch = ((int)(h / z)) & ~1;
	int cx = ((int)w - cw) / 2;
	int cy = ((int)h - ch) / 2;
	if (cur_cam == CAM_REAR && rear_bggr_flipped && z > 1.01f)
		snprintf(vf, sizeof(vf), "hflip,vflip,crop=%d:%d:%d:%d", cw, ch, cx, cy);
	else if (cur_cam == CAM_REAR && rear_bggr_flipped)
		snprintf(vf, sizeof(vf), "hflip,vflip");
	else if (z > 1.01f)
		snprintf(vf, sizeof(vf), "crop=%d:%d:%d:%d", cw, ch, cx, cy);
	if (save_rot_filter()[0]) {
		size_t n = strlen(vf);
		snprintf(vf + n, sizeof(vf) - n, "%s%s", n ? "," : "", save_rot_filter());
	}

	pid_t pid = fork();
	if (pid == 0) {
		child_setup();
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) { dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2); close(devnull); }
		if (vf[0])
			execlp("ffmpeg", "ffmpeg", "-y", "-f", "rawvideo", "-pix_fmt", "yuv420p",
			       "-s", szbuf, "-i", enc_raw_path, "-vf", vf, "-q:v", "2", outpath, (char *)NULL);
		else
			execlp("ffmpeg", "ffmpeg", "-y", "-f", "rawvideo", "-pix_fmt", "yuv420p",
			       "-s", szbuf, "-i", enc_raw_path, "-q:v", "2", outpath, (char *)NULL);
		_exit(127);
	} else if (pid > 0) {
		enc_pid = pid;
		snprintf(last_media, sizeof(last_media), "%s", outpath);
		make_thumb(data, w, h, stride);
		settings_save();
	} else {
		unlink(enc_raw_path);
		show_toast("Can't start the photo encoder", 2500);
	}
}

static void capture_photo_maxres(void)
{
	uint32_t rw = max_w[cur_cam];
	uint32_t rh = max_h[cur_cam];
	int saved_cam = cur_cam;
	cam_no_gpu = 1;
	int full_ok = cam_start(saved_cam, rw, rh) == 0;
	cam_no_gpu = 0;
	if (full_ok) {
		struct pollfd pfd = { .fd = vfd, .events = POLLIN };
		int got = 0;
		for (int i = 0; i < 8; i++) {
			if (poll(&pfd, 1, 2000) <= 0) break;
			struct v4l2_buffer buf = {
				.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
				.memory = V4L2_MEMORY_MMAP,
			};
			if (xioctl(vfd, VIDIOC_DQBUF, &buf) < 0) break;
			if (i >= 5 && buf.bytesused > 0) {
				save_i420_to_jpeg(vbufs[buf.index].ptr, buf.bytesused, cam_w, cam_h, cam_stride);
				got = 1;
			}
			xioctl(vfd, VIDIOC_QBUF, &buf);
			if (got) break;
		}
		if (!got) show_toast("Full-res capture failed", 2000);
	} else {
		show_toast("Full-res capture failed", 2000);
	}
	if (cam_start_mode(saved_cam) < 0)
		show_toast("Camera unavailable - retrying", 2500);	/* the watchdog retries */
}

/* ---------- double-buffered Wayland shm ---------- */
static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct wl_seat *seat;
static struct wl_touch *touch;
static struct wl_pointer *pointer;
static struct wl_keyboard *kbd;
static struct wl_surface *surf;
static struct wl_subcompositor *subcomp;
static struct wp_viewporter *viewporter;
static struct zwp_linux_dmabuf_v1 *dmabuf;
static struct wl_surface *vsurf;		/* video, below the UI surface */
static struct wl_subsurface *vsub;
static struct wp_viewport *vport;
static struct { int x, y, w, h, tr; float z; int sw, sh; } vgeo = { -1, -1, -1, -1, -1, -1.0f, -1, -1 };
static struct xdg_surface *xdg_surf;
static struct xdg_toplevel *toplevel;
static struct zwp_idle_inhibit_manager_v1 *idle_mgr;
static struct zwp_idle_inhibitor_v1 *idle_inh;

/* keep the screen on while recording */
static void rec_idle_inhibit(int on)
{
	if (on && idle_mgr && surf && !idle_inh) {
		idle_inh = zwp_idle_inhibit_manager_v1_create_inhibitor(idle_mgr, surf);
	} else if (!on && idle_inh) {
		zwp_idle_inhibitor_v1_destroy(idle_inh);
		idle_inh = NULL;
	}
}

static int win_w = 1024, win_h = 768;
static int configured;
static volatile sig_atomic_t quit_flag;

struct shm_slot {
	struct wl_buffer *buf;
	uint32_t *px;
	size_t sz;
	int busy;
};
static struct shm_slot slots[2];
static int fb_w, fb_h;
static uint32_t *fb;

/* button rects */
struct rect { int x, y, w, h; };
static struct rect btn_shutter, btn_flip, btn_res, btn_mode, btn_zoom, btn_af, btn_close, prev_rect, zoom_track;
/* rear manual focus slider and zoom -/+ buttons */
static struct rect focus_track, btn_zminus, btn_zplus;
static int focus_dragging = 0, focus_touch_id = -1;

static int hit(struct rect r, int x, int y)
{
	return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void buf_release(void *data, struct wl_buffer *b)
{
	(void)b;
	struct shm_slot *sl = data;
	sl->busy = 0;
}
static const struct wl_buffer_listener buf_l = { .release = buf_release };

static void shm_destroy(void)
{
	for (int i = 0; i < 2; i++) {
		if (slots[i].buf) { wl_buffer_destroy(slots[i].buf); slots[i].buf = NULL; }
		if (slots[i].px && slots[i].px != MAP_FAILED) { munmap(slots[i].px, slots[i].sz); slots[i].px = NULL; }
		slots[i].sz = 0; slots[i].busy = 0;
	}
	fb = NULL; fb_w = fb_h = 0;
}

static struct shm_slot *shm_acquire(int w, int h)
{
	if (w < 64) w = 64;
	if (h < 64) h = 64;
	if (w != fb_w || h != fb_h) {
		shm_destroy();
		size_t sz = (size_t)w * h * 4;
		for (int i = 0; i < 2; i++) {
			int fd = memfd_create("milux-camera-fb", MFD_CLOEXEC);
			if (fd < 0) return NULL;
			if (ftruncate(fd, sz) < 0) { close(fd); return NULL; }
			slots[i].px = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			if (slots[i].px == MAP_FAILED) { close(fd); slots[i].px = NULL; return NULL; }
			struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, sz);
			slots[i].buf = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
			wl_buffer_add_listener(slots[i].buf, &buf_l, &slots[i]);
			wl_shm_pool_destroy(pool);
			close(fd);
			slots[i].sz = sz;
			slots[i].busy = 0;
		}
		fb_w = w; fb_h = h;
	}
	for (int i = 0; i < 2; i++) {
		if (!slots[i].busy) return &slots[i];
	}
	return NULL; /* compositor still holding both buffers: skip frame */
}

/* ---------- fast software drawing ---------- */
static void fill_rect(int x, int y, int w, int h, uint32_t c)
{
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > fb_w) w = fb_w - x;
	if (y + h > fb_h) h = fb_h - y;
	for (int j = y; j < y + h; j++) {
		uint32_t *row = fb + (size_t)j * fb_w;
		for (int i = x; i < x + w; i++) row[i] = c | 0xff000000u;
	}
}

static void fill_round(struct rect r, int rad, uint32_t c, int alpha)
{
	int x0 = r.x < 0 ? 0 : r.x, y0 = r.y < 0 ? 0 : r.y;
	int x1 = r.x + r.w > fb_w ? fb_w : r.x + r.w;
	int y1 = r.y + r.h > fb_h ? fb_h : r.y + r.h;
	int r2 = rad * rad;
	uint32_t cr = (c >> 16) & 255, cg = (c >> 8) & 255, cb = c & 255;
	for (int y = y0; y < y1; y++) {
		uint32_t *row = fb + (size_t)y * fb_w;
		for (int x = x0; x < x1; x++) {
			int dx = 0, dy = 0;
			if (x < r.x + rad) dx = r.x + rad - x;
			else if (x >= r.x + r.w - rad) dx = x - (r.x + r.w - rad - 1);
			if (y < r.y + rad) dy = r.y + rad - y;
			else if (y >= r.y + r.h - rad) dy = y - (r.y + r.h - rad - 1);
			if (dx * dx + dy * dy > r2) continue;
			if (alpha >= 255) {
				row[x] = c | 0xff000000u;
			} else {
				/* premultiplied "over": also right above the transparent preview hole */
				uint32_t d = row[x], da = d >> 24;
				uint32_t dr = (cr * alpha + ((d >> 16) & 255) * (255 - alpha)) >> 8;
				uint32_t dg = (cg * alpha + ((d >> 8) & 255) * (255 - alpha)) >> 8;
				uint32_t db = (cb * alpha + (d & 255) * (255 - alpha)) >> 8;
				uint32_t oa = alpha + ((da * (255 - alpha)) >> 8);
				row[x] = (oa << 24) | (dr << 16) | (dg << 8) | db;
			}
		}
	}
}

static void draw_rect_outline(int x, int y, int w, int h, int th, uint32_t c)
{
	fill_rect(x, y, w, th, c);
	fill_rect(x, y + h - th, w, th, c);
	fill_rect(x, y, th, h, c);
	fill_rect(x + w - th, y, th, h, c);
}

static void draw_text_centered(struct rect r, const char *txt, float px, uint32_t color)
{
	if (!font_ok || !txt || !*txt) return;
	float scale = stbtt_ScaleForPixelHeight(&font_info, px);
	int asc, desc, gap;
	stbtt_GetFontVMetrics(&font_info, &asc, &desc, &gap);
	int total_w = 0;
	for (const char *p = txt; *p; p++) {
		int adv, lsb;
		stbtt_GetCodepointHMetrics(&font_info, *p, &adv, &lsb);
		total_w += (int)(adv * scale);
	}
	int x = r.x + (r.w - total_w) / 2;
	int base_y = r.y + (r.h + (int)((asc + desc) * scale)) / 2;
	uint32_t cr = (color >> 16) & 255, cg = (color >> 8) & 255, cb = color & 255;
	for (const char *p = txt; *p; p++) {
		int gw, gh, ox, oy, adv, lsb;
		unsigned char *bm = stbtt_GetCodepointBitmap(&font_info, 0, scale, *p, &gw, &gh, &ox, &oy);
		stbtt_GetCodepointHMetrics(&font_info, *p, &adv, &lsb);
		if (bm) {
			for (int j = 0; j < gh; j++) {
				int dy = base_y + oy + j;
				if (dy < 0 || dy >= fb_h) continue;
				for (int i = 0; i < gw; i++) {
					int dx = x + ox + i;
					if (dx < 0 || dx >= fb_w) continue;
					uint32_t a = bm[j * gw + i];
					if (!a) continue;
					uint32_t d = fb[(size_t)dy * fb_w + dx], da = d >> 24;
					uint32_t dr = (cr * a + ((d >> 16) & 255) * (255 - a)) >> 8;
					uint32_t dg = (cg * a + ((d >> 8) & 255) * (255 - a)) >> 8;
					uint32_t db = (cb * a + (d & 255) * (255 - a)) >> 8;
					uint32_t oa = a + ((da * (255 - a)) >> 8);
					fb[(size_t)dy * fb_w + dx] = (oa << 24) | (dr << 16) | (dg << 8) | db;
				}
			}
			stbtt_FreeBitmap(bm, NULL);
		}
		x += (int)(adv * scale);
	}
}

static inline uint32_t clamp8(int v) { return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

/*
 * The cameras are fixed in the body, the screen auto-rotates: turn the picture
 * by the screen rotation so it stays upright. The front preview is mirrored in
 * source space, which reverses the direction of the turn.
 */
static int preview_rot(void)
{
	/*
	 * The panel's natural orientation is portrait (transform "normal");
	 * the sensors read out landscape and need no turn when the screen is
	 * at transform 270 (wl_output counts the other way). Front: measured on the tablet (portrait needs a
	 * 90 degree turn counter-clockwise, i.e. 270 clockwise); the rear and
	 * the saved files turn the other way (no mirror).
	 */
	/* the mounting angles come from device.conf (mocha: rear 90, front 270) */
	if (cur_cam == CAM_FRONT)
		return (rot_front - disp_rot + 360) % 360;
	return (disp_rot + rot_rear) % 360;
}

/* ffmpeg filter that turns a saved (unmirrored) frame upright, or "" */
static const char *save_rot_filter(void)
{
	/* unmirrored: the front turns like a rear camera mounted at 360 - its angle */
	switch ((disp_rot + (cur_cam == CAM_FRONT ? 360 - rot_front : rot_rear)) % 360) {
	case 90: return "transpose=1";
	case 180: return "hflip,vflip";
	case 270: return "transpose=2";
	default: return "";
	}
}

static void ensure_luts(int dw, int dh, uint32_t sw, uint32_t sh)
{
	int rot = preview_rot();
	if (dw == lut_dw && dh == lut_dh && sw == lut_sw && sh == lut_sh &&
	    fabsf(zoom_val - lut_zoom_val) < 0.001f && cur_cam == lut_cam &&
	    rot == lut_rot && sx_lut && sy_lut && rx_lut && ry_lut)
		return;
	free(sx_lut); free(sy_lut); free(rx_lut); free(ry_lut);
	sx_lut = malloc(sizeof(int) * (size_t)dw);
	sy_lut = malloc(sizeof(int) * (size_t)dh);
	ry_lut = malloc(sizeof(int) * (size_t)dw);
	rx_lut = malloc(sizeof(int) * (size_t)dh);
	lut_dw = dw; lut_dh = dh; lut_sw = sw; lut_sh = sh;
	lut_zoom_val = zoom_val; lut_cam = cur_cam; lut_rot = rot;
	if (!sx_lut || !sy_lut || !rx_lut || !ry_lut) return;

	/* the picture as shown (after the turn) is ew x eh */
	int ew = (rot % 180) ? (int)sh : (int)sw;
	int eh = (rot % 180) ? (int)sw : (int)sh;
	float z = zoom_val;
	float cw = ew / z;
	float ch = eh / z;
	float x0 = (ew - cw) * 0.5f;
	float y0 = (eh - ch) * 0.5f;

	int flip_h = (cur_cam == CAM_REAR && rear_bggr_flipped) || (cur_cam == CAM_FRONT);
	int flip_v = (cur_cam == CAM_REAR && rear_bggr_flipped);

	for (int x = 0; x < dw; x++) {
		int ex = (int)(x0 + (float)x * cw / dw);
		if (ex >= ew) ex = ew - 1;
		int sx = 0, sy = 0;
		switch (rot) {
		case 0:   sx = ex; break;
		case 180: sx = (int)sw - 1 - ex; break;
		case 90:  sy = (int)sh - 1 - ex; break;	/* shown(ex,ey) = src(ey, sh-1-ex) */
		case 270: sy = ex; break;		/* shown(ex,ey) = src(sw-1-ey, ex) */
		}
		sx_lut[x] = flip_h ? ((int)sw - 1 - sx) : sx;
		ry_lut[x] = flip_v ? ((int)sh - 1 - sy) : sy;
	}
	for (int y = 0; y < dh; y++) {
		int ey = (int)(y0 + (float)y * ch / dh);
		if (ey >= eh) ey = eh - 1;
		int sx = 0, sy = 0;
		switch (rot) {
		case 0:   sy = ey; break;
		case 180: sy = (int)sh - 1 - ey; break;
		case 90:  sx = ey; break;
		case 270: sx = (int)sw - 1 - ey; break;
		}
		sy_lut[y] = flip_v ? ((int)sh - 1 - sy) : sy;
		rx_lut[y] = flip_h ? ((int)sw - 1 - sx) : sx;
	}
}

/* buffer pixel shown at display position (dx, dy) inside the preview */
static void preview_to_src(int dx, int dy, int *sx, int *sy)
{
	if (!sx_lut || dx < 0 || dy < 0 || dx >= lut_dw || dy >= lut_dh) {
		*sx = (int)cam_w / 2; *sy = (int)cam_h / 2;
		return;
	}
	if (lut_rot % 180) { *sx = rx_lut[dy]; *sy = ry_lut[dx]; }
	else { *sx = sx_lut[dx]; *sy = sy_lut[dy]; }
}

/* ---------- GPU preview (zero-copy: V4L2 dmabuf -> compositor) ---------- */
#define FOURCC_YUV420 0x32315559u		/* DRM_FORMAT_YUV420, same as V4L2 YU12 */
#define MOD_INVALID 0x00ffffffffffffffull	/* implicit (linear) layout */

/* a capture buffer back to the camera (neither the screen nor the encoder holds it) */
static int vbuf_requeue(unsigned idx)
{
	struct v4l2_buffer buf = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = V4L2_MEMORY_MMAP,
		.index = idx,
	};

	if (vfd < 0 || !streaming || idx >= n_vbufs)
		return -1;
	return xioctl(vfd, VIDIOC_QBUF, &buf);
}

static void gbuf_release(void *data, struct wl_buffer *b)
{
	(void)b;
	struct gpubuf *g = data;
	unsigned idx = (unsigned)(g - gbufs);

	if (!g->held)
		return;
	g->held = 0;
	if (vfd >= 0 && streaming && idx < n_vbufs && !rec_hold[idx]) {
		/*
		 * The compositor releases the buffer once a newer one is attached, but the GPU may
		 * still be sampling it for the frame on its way to the screen. The camera does not
		 * wait for the GPU's fences, so requeued now, its next picture would be written
		 * under the GPU's read: a horizontal tear. POLLOUT on the dma-buf waits for every
		 * fence on it (the GPU's reads included).
		 */
		if (g->fd >= 0) {
			struct pollfd pf = { .fd = g->fd, .events = POLLOUT };
			poll(&pf, 1, 50);
		}
		struct v4l2_buffer buf = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.memory = V4L2_MEMORY_MMAP,
			.index = idx,
		};
		xioctl(vfd, VIDIOC_QBUF, &buf);
	}
}
static const struct wl_buffer_listener gbuf_l = { .release = gbuf_release };

static int gpu_import_failed;
static void dp_created(void *d, struct zwp_linux_buffer_params_v1 *p, struct wl_buffer *b)
{ (void)p; *(struct wl_buffer **)d = b; }
static void dp_failed(void *d, struct zwp_linux_buffer_params_v1 *p)
{ (void)d; (void)p; gpu_import_failed = 1; }
static const struct zwp_linux_buffer_params_v1_listener dp_l = { .created = dp_created, .failed = dp_failed };

static int gpu_shown;		/* a camera frame is attached to the video surface */
static void render_ui(const uint8_t *frame);

static void gpu_drop_buffers(void)
{
	/* paint the preview area opaque first: the hole would show the desktop until the next frame */
	if (gpu_shown) {
		gpu_shown = 0;
		if (fb) render_ui(NULL);
	}
	if (vsurf) {
		wl_surface_attach(vsurf, NULL, 0, 0);
		wl_surface_commit(vsurf);
	}
	for (unsigned i = 0; i < MAX_BUFS; i++) {
		if (gbufs[i].wb) wl_buffer_destroy(gbufs[i].wb);
		if (gbufs[i].fd >= 0) close(gbufs[i].fd);
		gbufs[i].wb = NULL; gbufs[i].fd = -1; gbufs[i].held = 0;
	}
	vgeo.w = -1;	/* force the geometry again */
}

static int gpu_make_buffers(void)
{
	if (!dmabuf || !vsurf || !viewporter)
		return -1;
	for (unsigned i = 0; i < n_vbufs; i++) {
		struct v4l2_exportbuffer eb = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .index = i, .plane = 0,
			.flags = O_RDONLY | O_CLOEXEC,
		};
		if (xioctl(vfd, VIDIOC_EXPBUF, &eb) < 0)
			return -1;
		gbufs[i].fd = eb.fd;

		uint32_t ys = cam_stride, cs = cam_stride / 2;
		uint32_t uoff = ys * cam_h, voff = uoff + cs * (cam_h / 2);
		struct zwp_linux_buffer_params_v1 *pp = zwp_linux_dmabuf_v1_create_params(dmabuf);
		uint32_t mhi = (uint32_t)(MOD_INVALID >> 32), mlo = (uint32_t)MOD_INVALID;
		zwp_linux_buffer_params_v1_add(pp, eb.fd, 0, 0, ys, mhi, mlo);
		zwp_linux_buffer_params_v1_add(pp, eb.fd, 1, uoff, cs, mhi, mlo);
		zwp_linux_buffer_params_v1_add(pp, eb.fd, 2, voff, cs, mhi, mlo);
		struct wl_buffer *wb = NULL;
		gpu_import_failed = 0;
		zwp_linux_buffer_params_v1_add_listener(pp, &dp_l, &wb);
		zwp_linux_buffer_params_v1_create(pp, (int)cam_w, (int)cam_h, FOURCC_YUV420, 0);
		wl_display_roundtrip(dpy);
		zwp_linux_buffer_params_v1_destroy(pp);
		if (gpu_import_failed || !wb)
			return -1;
		wl_buffer_add_listener(wb, &gbuf_l, &gbufs[i]);
		gbufs[i].wb = wb;
		gbufs[i].held = 0;
	}
	return 0;
}

/*
 * The compositor turns, mirrors, crops (zoom) and scales the camera buffer;
 * the same picture the CPU blit drew: shown = rotate_cw(rot)(flip(src)).
 */
static void gpu_set_geometry(int x, int y, int w, int h, int rot, uint32_t sw, uint32_t sh)
{
	int flip_h = (cur_cam == CAM_REAR && rear_bggr_flipped) || (cur_cam == CAM_FRONT);
	int flip_v = (cur_cam == CAM_REAR && rear_bggr_flipped);
	int tr;

	if (flip_h && flip_v)
		tr = ((rot + 180) % 360) / 90;				/* a turn by 180 */
	else if (flip_h)
		tr = WL_OUTPUT_TRANSFORM_FLIPPED + ((360 - rot) % 360) / 90;
	else
		tr = rot / 90;

	if (x == vgeo.x && y == vgeo.y && w == vgeo.w && h == vgeo.h && tr == vgeo.tr &&
	    fabsf(zoom_val - vgeo.z) < 0.001f && (int)sw == vgeo.sw && (int)sh == vgeo.sh)
		return;
	vgeo.x = x; vgeo.y = y; vgeo.w = w; vgeo.h = h; vgeo.tr = tr;
	vgeo.z = zoom_val; vgeo.sw = (int)sw; vgeo.sh = (int)sh;

	int ew = (tr & 1) ? (int)sh : (int)sw, eh = (tr & 1) ? (int)sw : (int)sh;
	double cw = ew / zoom_val, ch = eh / zoom_val;
	wl_surface_set_buffer_transform(vsurf, tr);
	wp_viewport_set_source(vport, wl_fixed_from_double((ew - cw) / 2), wl_fixed_from_double((eh - ch) / 2),
			       wl_fixed_from_double(cw), wl_fixed_from_double(ch));
	wp_viewport_set_destination(vport, w, h);
	wl_subsurface_set_position(vsub, x, y);	/* applied with the UI commit */
	wl_surface_commit(vsurf);
}

/* show V4L2 buffer idx; returns 1 if the compositor now holds it (don't re-queue) */
static int gpu_show(unsigned idx)
{
	if (!gpu_preview || !vsurf || idx >= n_vbufs || !gbufs[idx].wb)
		return 0;
	/* a new stream size: the viewport takes it before the buffer (see blit_preview) */
	if (!gpu_shown && fb && (vgeo.sw != (int)cam_w || vgeo.sh != (int)cam_h))
		render_ui(NULL);
	gbufs[idx].held = 1;
	wl_surface_attach(vsurf, gbufs[idx].wb, 0, 0);
	if (!gpu_shown) {
		gpu_shown = 1;
		vgeo.w = -1;		/* cut the hole again, at once */
		last_ui_ms = 0;
	}
	wl_surface_damage_buffer(vsurf, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(vsurf);
	return 1;
}

static void blit_preview(const uint8_t *yuv, uint32_t sw, uint32_t sh, uint32_t sstride)
{
	int bar_h = 112;
	int avail_h = fb_h - bar_h;
	if (avail_h < 64) avail_h = fb_h;
	int rot = preview_rot();
	uint32_t ew = (rot % 180) ? sh : sw, eh = (rot % 180) ? sw : sh;
	int dw = fb_w, dh = (int)((uint64_t)fb_w * eh / ew);
	if (dh > avail_h) { dh = avail_h; dw = (int)((uint64_t)avail_h * ew / eh); }
	int ox = (fb_w - dw) / 2;
	int oy = (avail_h - dh) / 2;
	prev_rect = (struct rect){ ox, oy, dw, dh };

	/* Clear only margins + bottom control bar (never clear behind the preview!) */
	uint32_t bg = 0x0b0c0e;
	if (oy > 0) fill_rect(0, 0, fb_w, oy, bg);
	if (oy + dh < fb_h) fill_rect(0, oy + dh, fb_w, fb_h - (oy + dh), bg);
	if (ox > 0) fill_rect(0, oy, ox, dh, bg);
	if (ox + dw < fb_w) fill_rect(ox + dw, oy, fb_w - (ox + dw), dh, bg);
	if (gpu_preview && vsurf && !gpu_shown) {
		/* no camera frame yet (start, camera switch): black, not the desktop through the hole.
		 * The viewport still takes the new size now: the first buffer of a smaller size
		 * against the old source rectangle is a protocol error (the compositor drops us). */
		gpu_set_geometry(ox, oy, dw, dh, rot, sw, sh);
		fill_rect(ox, oy, dw, dh, bg);
		draw_text_centered(prev_rect, "Starting camera...", 22, 0x8a8c94);
		return;
	}
	if (gpu_preview && vsurf) {
		/* transparent hole: the compositor shows the video surface underneath */
		for (int j = oy; j < oy + dh && j < fb_h; j++)
			memset(fb + (size_t)j * fb_w + ox, 0, sizeof(uint32_t) * (size_t)dw);
		gpu_set_geometry(ox, oy, dw, dh, rot, sw, sh);
		ensure_luts(dw, dh, sw, sh);	/* tap-to-focus mapping */
		return;
	}
	if (!yuv) { fill_rect(ox, oy, dw, dh, bg); return; }

	ensure_luts(dw, dh, sw, sh);
	if (!sx_lut || !sy_lut) return;

	const uint8_t *yplane = yuv;
	const uint8_t *uplane = yuv + (size_t)sstride * sh;
	const uint8_t *vplane = uplane + (size_t)(sstride >> 1) * (sh >> 1);
	uint32_t uv_stride = sstride >> 1;

	if (rot % 180) {
		if (!rx_lut || !ry_lut) return;
		/* turned 90/270: each display row is one source column */
		for (int dy = 0; dy < dh; dy++) {
			int sx = rx_lut[dy], cx = sx >> 1;
			uint32_t *out = fb + (size_t)(oy + dy) * fb_w + ox;
			for (int dx = 0; dx < dw; dx++) {
				int sy = ry_lut[dx];
				int u = uplane[(size_t)(sy >> 1) * uv_stride + cx] - 128;
				int v = vplane[(size_t)(sy >> 1) * uv_stride + cx] - 128;
				int y = yplane[(size_t)sy * sstride + sx];
				out[dx] = 0xff000000u | (clamp8(y + ((359 * v) >> 8)) << 16) |
					  (clamp8(y - ((88 * u + 183 * v) >> 8)) << 8) |
					  clamp8(y + ((454 * u) >> 8));
			}
		}
		return;
	}

	/* Fast LUT-driven BT.601 YUV420 -> XRGB8888 (zero per-pixel divides) */
	for (int dy = 0; dy < dh; dy++) {
		int sy = sy_lut[dy];
		const uint8_t *yr = yplane + (size_t)sy * sstride;
		const uint8_t *ur = uplane + (size_t)(sy >> 1) * uv_stride;
		const uint8_t *vr = vplane + (size_t)(sy >> 1) * uv_stride;
		uint32_t *out = fb + (size_t)(oy + dy) * fb_w + ox;
		int prev_cx = -1, rv = 0, guv = 0, bu = 0;
		for (int dx = 0; dx < dw; dx++) {
			int sx = sx_lut[dx];
			int cx = sx >> 1;
			if (cx != prev_cx) {
				int u = ur[cx] - 128;
				int v = vr[cx] - 128;
				rv = (359 * v) >> 8;
				guv = (88 * u + 183 * v) >> 8;
				bu = (454 * u) >> 8;
				prev_cx = cx;
			}
			int y = yr[sx];
			out[dx] = 0xff000000u | (clamp8(y + rv) << 16) | (clamp8(y - guv) << 8) | clamp8(y + bu);
		}
	}
}

/* ---------- camera-app features: settings, thumbnail, timer, grid, sound ---------- */
#define THUMB 88
static int grid_on = 0;
static int timer_s = 0;			/* self-timer: 0, 3, 10 */
static int sound_on = 1;
static uint64_t countdown_end_ms = 0;
static uint32_t thumb_px[THUMB * THUMB];
static int thumb_valid = 0;
static struct rect btn_timer, btn_grid, btn_thumb;
static unsigned long long storage_free_cache = ~0ULL;
static uint64_t storage_checked_ms = 0;

static void settings_path(char *out, size_t n)
{
	const char *cfg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");

	if (cfg && *cfg)
		snprintf(out, n, "%s/milux-camera/settings", cfg);
	else
		snprintf(out, n, "%s/.config/milux-camera/settings", home ? home : "/tmp");
}

static void settings_save(void)
{
	char p[300], tmp[310], dir[300];

	settings_path(p, sizeof(p));
	snprintf(dir, sizeof(dir), "%s", p);
	char *sl = strrchr(dir, '/');
	if (sl) {
		*sl = 0;
		char *s2 = strrchr(dir, '/');
		if (s2) { *s2 = 0; mkdir(dir, 0755); *s2 = '/'; }
		mkdir(dir, 0755);
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f)
		return;
	fprintf(f, "camera=%s\nmode=%s\nstill=%s\nvideo=%s\ngrid=%d\ntimer=%d\nsound=%d\nlast=%s\n",
		cur_cam == CAM_FRONT ? "front" : "rear", video_mode ? "video" : "photo",
		max_res_still ? "max" : "720p", video_1080 ? "1080" : "720", grid_on, timer_s, sound_on, last_media);
	if (fclose(f) == 0)
		rename(tmp, p);
	else
		unlink(tmp);
}

static void settings_load(void)
{
	char p[300], line[600];

	settings_path(p, sizeof(p));
	FILE *f = fopen(p, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *v = strchr(line, '=');
		if (!v)
			continue;
		*v++ = 0;
		v[strcspn(v, "\n")] = 0;
		if (!strcmp(line, "camera")) cur_cam = strcmp(v, "front") ? CAM_REAR : CAM_FRONT;
		else if (!strcmp(line, "mode")) video_mode = !strcmp(v, "video");
		else if (!strcmp(line, "still")) max_res_still = !strcmp(v, "max");
		else if (!strcmp(line, "video")) video_1080 = !strcmp(v, "1080");
		else if (!strcmp(line, "grid")) grid_on = atoi(v) ? 1 : 0;
		else if (!strcmp(line, "timer")) { timer_s = atoi(v); if (timer_s != 3 && timer_s != 10) timer_s = 0; }
		else if (!strcmp(line, "sound")) sound_on = atoi(v) ? 1 : 0;
		else if (!strcmp(line, "last") && access(v, R_OK) == 0) snprintf(last_media, sizeof(last_media), "%s", v);
	}
	fclose(f);
}

/* newest IMG_* / VID_* in ~/Pictures/Camera and ~/Videos/Camera (first run) */
static void find_last_media(void)
{
	const char *home = getenv("HOME");
	const char *subs[] = { "Pictures/Camera", "Videos/Camera" };
	time_t best = 0;

	if (last_media[0] || !home)
		return;
	for (int k = 0; k < 2; k++) {
		char dir[300];
		snprintf(dir, sizeof(dir), "%s/%s", home, subs[k]);
		DIR *d = opendir(dir);
		struct dirent *e;
		if (!d)
			continue;
		while ((e = readdir(d))) {
			char p[600];
			struct stat st;
			if (strncmp(e->d_name, "IMG_", 4) && strncmp(e->d_name, "VID_", 4))
				continue;
			snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
			if (stat(p, &st) == 0 && S_ISREG(st.st_mode) && st.st_mtime > best) {
				best = st.st_mtime;
				snprintf(last_media, sizeof(last_media), "%s", p);
			}
		}
		closedir(d);
	}
}

static void spawn_detached(const char *const *argv)
{
	pid_t pid = fork();

	if (pid == 0) {
		/* grandchild: nobody has to reap it */
		if (fork() != 0)
			_exit(0);
		child_setup();
		setsid();
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) { dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2); close(devnull); }
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

static void play_shutter(void)
{
	static const char snd[] = "/usr/share/sounds/freedesktop/stereo/camera-shutter.oga";

	if (!sound_on || access(snd, R_OK) != 0 || !in_path("paplay"))
		return;
	const char *argv[] = { "paplay", snd, NULL };
	spawn_detached(argv);
}

static void open_last_media(void)
{
	if (!last_media[0]) {
		show_toast("No photos or videos yet", 1500);
		return;
	}
	if (rec_state != REC_IDLE && strstr(last_media, rec_out_name)) {
		show_toast("Still saving the video...", 1500);
		return;
	}
	if (access(last_media, R_OK) != 0) {
		show_toast("The last file is gone", 1500);
		last_media[0] = 0;
		thumb_valid = 0;
		return;
	}
	const char *argv[] = { "xdg-open", last_media, NULL };
	spawn_detached(argv);
}

/*
 * THUMB x THUMB centre square of the frame as it will be saved: the rear
 * sensor's 180 degree mounting, the screen rotation and the zoom crop.
 */
static void make_thumb(const uint8_t *yuv, uint32_t w, uint32_t h, uint32_t stride)
{
	int rot = (disp_rot + 90) % 360;	/* same as save_rot_filter() */
	int flip = cur_cam == CAM_REAR && rear_bggr_flipped;
	uint32_t uw = (rot % 180) ? h : w, uh = (rot % 180) ? w : h;
	uint32_t side = uw < uh ? uw : uh;
	float z = zoom_val > 1.0f ? zoom_val : 1.0f;
	const uint8_t *U = yuv + (size_t)stride * h, *V = U + (size_t)(stride / 2) * (h / 2);

	for (int ty = 0; ty < THUMB; ty++) {
		for (int tx = 0; tx < THUMB; tx++) {
			/* point in the upright, zoom-cropped image */
			float X = uw / 2.0f + ((tx + 0.5f) / THUMB - 0.5f) * side / z;
			float Y = uh / 2.0f + ((ty + 0.5f) / THUMB - 0.5f) * side / z;
			int ix, iy, X_ = (int)X, Y_ = (int)Y;

			switch (rot) {	/* undo the clockwise turn */
			case 90:  ix = Y_;                iy = (int)h - 1 - X_; break;
			case 180: ix = (int)w - 1 - X_;   iy = (int)h - 1 - Y_; break;
			case 270: ix = (int)w - 1 - Y_;   iy = X_; break;
			default:  ix = X_;                iy = Y_; break;
			}
			if (flip) { ix = (int)w - 1 - ix; iy = (int)h - 1 - iy; }
			if (ix < 0) ix = 0;
			if (iy < 0) iy = 0;
			if (ix >= (int)w) ix = w - 1;
			if (iy >= (int)h) iy = h - 1;
			int yy = yuv[(size_t)iy * stride + ix];
			int u = U[(size_t)(iy / 2) * (stride / 2) + ix / 2] - 128;
			int v = V[(size_t)(iy / 2) * (stride / 2) + ix / 2] - 128;
			thumb_px[ty * THUMB + tx] = 0xff000000u |
				(clamp8(yy + ((359 * v) >> 8)) << 16) |
				(clamp8(yy - ((88 * u + 183 * v) >> 8)) << 8) |
				clamp8(yy + ((454 * u) >> 8));
		}
	}
	thumb_valid = 1;
}

static void draw_thumb(struct rect r)
{
	if (thumb_valid) {
		for (int y = 0; y < THUMB && r.y + y < fb_h; y++) {
			if (r.y + y < 0) continue;
			uint32_t *row = fb + (size_t)(r.y + y) * fb_w + r.x;
			for (int x = 0; x < THUMB && r.x + x < fb_w; x++)
				row[x] = thumb_px[y * THUMB + x];
		}
		draw_rect_outline(r.x - 2, r.y - 2, THUMB + 4, THUMB + 4, 2, 0xf2f2f5);
	} else if (last_media[0]) {
		fill_round(r, 14, 0x2c2e36, 230);
		draw_text_centered(r, strstr(last_media, ".mp4") ? "VIDEO" : "PHOTO", 16, 0xf2f2f5);
	}
}

static void start_countdown(void)
{
	countdown_end_ms = now_ms() + (uint64_t)timer_s * 1000;
}

static void storage_text(char *out, size_t n)
{
	uint64_t t = now_ms();

	out[0] = 0;
	if (t - storage_checked_ms > 5000 || storage_free_cache == ~0ULL) {
		char dir[256];
		storage_checked_ms = t;
		if (media_dir(dir, sizeof(dir), "Videos") == 0)
			storage_free_cache = free_bytes(dir);
	}
	if (storage_free_cache == ~0ULL)
		return;
	if (video_mode) {
		double bps = (cam_w * cam_h > 1280 * 720 ? 24e6 : 12e6) + 96e3;
		double secs = (double)(storage_free_cache > REC_MIN_FREE_RUN ?
				       storage_free_cache - REC_MIN_FREE_RUN : 0) * 8 / bps;
		unsigned long m = (unsigned long)(secs / 60);
		if (m >= 60)
			snprintf(out, n, "%luh %02lum left", m / 60, m % 60);
		else
			snprintf(out, n, "%lu min left", m);
	} else {
		snprintf(out, n, "%.1f GB free", storage_free_cache / 1e9);
	}
}

static void render_ui(const uint8_t *frame_yuv)
{
	if (!configured) return;
	struct shm_slot *sl = shm_acquire(win_w, win_h);
	if (!sl) return;
	fb = sl->px;
	uint64_t t = now_ms();

	blit_preview(frame_yuv, cam_w, cam_h, cam_stride);

	/* Focus box */
	if (cur_cam == CAM_REAR && (af_state == AF_COARSE || af_state == AF_FINE || (af_state == AF_LOCKED && t < af_lock_until_ms))) {
		int cx = (af_fx > 0 && af_disp_x >= 0) ? af_disp_x : prev_rect.x + prev_rect.w / 2;
		int cy = (af_fx > 0 && af_disp_y >= 0) ? af_disp_y : prev_rect.y + prev_rect.h / 2;
		int sz = 96;
		uint32_t col = (af_state == AF_LOCKED) ? 0x35d07f : 0x4f9cff;
		draw_rect_outline(cx - sz / 2, cy - sz / 2, sz, sz, 3, col);
	}

	/* Top status bar */
	char info[96];
	if (rec_active) {
		uint64_t secs = (t - rec_start_ms) / 1000;
		snprintf(info, sizeof(info), "REC  %02llu:%02llu  %ux%u",
			 (unsigned long long)(secs / 60), (unsigned long long)(secs % 60), cam_w, cam_h);
		struct rect badge = { 16, 16, 268, 38 };
		fill_round(badge, 12, ((t / 500) & 1) ? 0xc0202b : 0x6e141a, 220);
		draw_text_centered(badge, info, 20, 0xffffff);
	} else {
		char st[40];
		storage_text(st, sizeof(st));
		snprintf(info, sizeof(info), "%s  %ux%u  %.0f fps%s%s",
			 cur_cam == CAM_FRONT ? "FRONT" : "REAR", cam_w, cam_h, cur_fps,
			 st[0] ? "  |  " : "", st);
		struct rect badge = { 16, 16, st[0] ? 430 : 268, 38 };
		if (badge.x + badge.w > fb_w / 2 - 74)
			badge.w = fb_w / 2 - 74 - badge.x;
		fill_round(badge, 12, 0x000000, 145);
		draw_text_centered(badge, info, st[0] ? 17 : 20, 0xf2f2f5);
	}

	btn_close = (struct rect){ fb_w - 64, 16, 48, 38 };
	fill_round(btn_close, 12, 0x000000, 155);
	draw_text_centered(btn_close, "X", 22, 0xf2f2f5);

	/* rule-of-thirds grid over the picture */
	if (grid_on && prev_rect.w > 0) {
		for (int k = 1; k < 3; k++) {
			struct rect vl = { prev_rect.x + prev_rect.w * k / 3 - 1, prev_rect.y, 2, prev_rect.h };
			struct rect hl = { prev_rect.x, prev_rect.y + prev_rect.h * k / 3 - 1, prev_rect.w, 2 };
			fill_round(vl, 0, 0xffffff, 110);
			fill_round(hl, 0, 0xffffff, 110);
		}
	}

	/* timer and grid toggles next to the mode button */
	{
		int tx0 = fb_w / 2 + 76, ty0 = 16;
		if (tx0 + 212 > fb_w - 72) { tx0 = fb_w - 72 - 212; ty0 = 62; }
		btn_timer = (struct rect){ tx0, ty0, 104, 38 };
		btn_grid = (struct rect){ tx0 + 110, ty0, 100, 38 };
		char tt[16];
		snprintf(tt, sizeof(tt), timer_s ? "TIMER %ds" : "TIMER", timer_s);
		fill_round(btn_timer, 12, timer_s ? 0x4f7cff : 0x000000, timer_s ? 230 : 155);
		draw_text_centered(btn_timer, tt, 17, 0xf2f2f5);
		fill_round(btn_grid, 12, grid_on ? 0x4f7cff : 0x000000, grid_on ? 230 : 155);
		draw_text_centered(btn_grid, "GRID", 17, 0xf2f2f5);
	}

	/* self-timer countdown */
	if (countdown_end_ms) {
		int left = (int)((countdown_end_ms - t + 999) / 1000);
		if (countdown_end_ms <= t) left = 0;
		char ct[8];
		snprintf(ct, sizeof(ct), "%d", left);
		struct rect cr = { prev_rect.x + prev_rect.w / 2 - 70, prev_rect.y + prev_rect.h / 2 - 70, 140, 140 };
		fill_round(cr, 70, 0x000000, 150);
		draw_text_centered(cr, ct, 80, 0xffffff);
	}

	/* Bottom control strip */
	int by = fb_h - 102;
	int cx = fb_w / 2;
	btn_shutter = (struct rect){ cx - 44, by, 88, 88 };
	fill_round(btn_shutter, 44, 0xf2f2f5, 255);
	if (video_mode && rec_active) {
		struct rect stop_sq = { cx - 18, by + 26, 36, 36 };
		fill_round(stop_sq, 6, 0xff3b47, 255);
	} else if (video_mode) {
		struct rect inner = { cx - 32, by + 12, 64, 64 };
		fill_round(inner, 32, 0xff3b47, 255);
	} else {
		struct rect inner = { cx - 34, by + 10, 68, 68 };
		fill_round(inner, 34, (enc_pid > 0) ? 0xff4d5a : 0xffffff, 255);
	}

	btn_flip = (struct rect){ cx - 190, by + 14, 112, 60 };
	fill_round(btn_flip, 18, 0x2c2e36, 255);
	draw_text_centered(btn_flip, cur_cam == CAM_FRONT ? "REAR" : "FRONT", 20, 0xf2f2f5);

	/* last photo/video, bottom left beside the controls: tap to open */
	btn_thumb = (struct rect){ 20, by, THUMB, THUMB };
	if (thumb_valid || last_media[0])
		draw_thumb(btn_thumb);
	else
		btn_thumb = (struct rect){ 0, 0, 0, 0 };

	btn_res = (struct rect){ cx + 78, by + 14, 108, 60 };
	if (!video_mode) {
		fill_round(btn_res, 18, max_res_still ? 0x4f7cff : 0x2c2e36, 255);
		draw_text_centered(btn_res, max_res_still ? (cur_cam == CAM_FRONT ? "5 MP" : "8 MP") : "HD", 20, 0xf2f2f5);
	} else {
		fill_round(btn_res, 18, video_1080 ? 0x4f7cff : 0x2c2e36, video_1080 ? 255 : 190);
		draw_text_centered(btn_res, video_1080 ? "FHD" : "HD", 20, 0xf2f2f5);
	}

	btn_mode = (struct rect){ cx - 66, 16, 132, 38 };
	fill_round(btn_mode, 12, video_mode ? 0xc0202b : 0x000000, video_mode ? 220 : 155);
	draw_text_centered(btn_mode, video_mode ? "VIDEO" : "PHOTO", 19, 0xf2f2f5);

	btn_zoom = (struct rect){ fb_w - 116, by + 14, 92, 60 };
	char ztxt[16];
	snprintf(ztxt, sizeof(ztxt), "%.1fx", zoom_val);
	fill_round(btn_zoom, 18, zoom_val > 1.01f ? 0x4f7cff : 0x2c2e36, 255);
	draw_text_centered(btn_zoom, ztxt, 22, 0xf2f2f5);

	/* Continuous touch-drag zoom slider right above the control bar */
	int tw = fb_w > 540 ? 400 : fb_w - 140;
	if (tw < 140) tw = 140;
	zoom_track = (struct rect){ cx - tw / 2, by - 46, tw, 38 };
	struct rect pill = { zoom_track.x, zoom_track.y + 15, zoom_track.w, 8 };
	fill_round(pill, 4, 0x000000, 165);
	float frac = (zoom_val - ZOOM_MIN) / (ZOOM_MAX - ZOOM_MIN);
	if (frac < 0.0f) frac = 0.0f;
	if (frac > 1.0f) frac = 1.0f;
	int fill_w = (int)(frac * zoom_track.w);
	if (fill_w > 8) {
		struct rect active = { zoom_track.x, zoom_track.y + 15, fill_w, 8 };
		fill_round(active, 4, 0x4f7cff, 240);
	}
	int tx = zoom_track.x + fill_w;
	struct rect thumb = { tx - 14, zoom_track.y + 5, 28, 28 };
	fill_round(thumb, 14, zoom_dragging ? 0x4f7cff : 0xffffff, 255);

	/* zoom out / in buttons at the ends of the zoom slider */
	btn_zminus = (struct rect){ zoom_track.x - 56, zoom_track.y, 44, 38 };
	btn_zplus = (struct rect){ zoom_track.x + zoom_track.w + 12, zoom_track.y, 44, 38 };
	fill_round(btn_zminus, 12, 0x000000, 165);
	draw_text_centered(btn_zminus, "-", 26, 0xffffff);
	fill_round(btn_zplus, 12, 0x000000, 165);
	draw_text_centered(btn_zplus, "+", 26, 0xffffff);

	/* AF between the thumbnail and FRONT/REAR, narrower when the screen is (portrait) */
	{
		int afw = btn_flip.x - 8 - (20 + THUMB + 8);
		if (afw > 92) afw = 92;
		if (afw < 56) afw = 56;
		btn_af = (struct rect){ btn_flip.x - 8 - afw, by + 14, afw, 60 };
	}
	focus_track = (struct rect){ 0, 0, 0, 0 };
	if (cur_cam == CAM_REAR && vcm_fd >= 0) {
		fill_round(btn_af, 18, (af_state == AF_COARSE || af_state == AF_FINE) ? 0x4f7cff :
			   manual_focus ? 0x8a5cf5 : 0x2c2e36, 255);
		draw_text_centered(btn_af, manual_focus ? "AUTO" : "AF", 22, 0xf2f2f5);

		/* manual focus: far (left) .. near (right) */
		focus_track = (struct rect){ zoom_track.x, zoom_track.y - 50, zoom_track.w, 38 };
		struct rect fpill = { focus_track.x, focus_track.y + 15, focus_track.w, 8 };
		fill_round(fpill, 4, 0x000000, 165);
		int fw = af_pos * focus_track.w / 1023;
		if (fw < 0) fw = 0;
		if (fw > focus_track.w) fw = focus_track.w;
		if (manual_focus && fw > 8) {
			struct rect fact = { focus_track.x, focus_track.y + 15, fw, 8 };
			fill_round(fact, 4, 0x8a5cf5, 240);
		}
		struct rect fthumb = { focus_track.x + fw - 14, focus_track.y + 5, 28, 28 };
		fill_round(fthumb, 14, focus_dragging ? 0x8a5cf5 : 0xffffff, 255);
		struct rect flab_l = { focus_track.x - 64, focus_track.y, 56, 38 };
		struct rect flab_r = { focus_track.x + focus_track.w + 8, focus_track.y, 64, 38 };
		draw_text_centered(flab_l, "far", 18, 0xffffff);
		draw_text_centered(flab_r, "near", 18, 0xffffff);
	}

	/* Toast notification */
	if (t < toast_until_ms && toast_msg[0]) {
		struct rect tr = { cx - 180, prev_rect.y + prev_rect.h - 58, 360, 42 };
		fill_round(tr, 14, 0x000000, 185);
		draw_text_centered(tr, toast_msg, 20, 0xffffff);
	}

	/* Shutter flash */
	if (t < flash_until_ms)
		fill_rect(0, 0, fb_w, fb_h, 0xffffff);

	sl->busy = 1;
	wl_surface_attach(surf, sl->buf, 0, 0);
	wl_surface_damage_buffer(surf, 0, 0, fb_w, fb_h);
	wl_surface_commit(surf);
}

static void set_zoom_from_x(int x)
{
	if (zoom_track.w <= 0) return;
	float frac = (float)(x - zoom_track.x) / (float)zoom_track.w;
	if (frac < 0.0f) frac = 0.0f;
	if (frac > 1.0f) frac = 1.0f;
	zoom_val = ZOOM_MIN + frac * (ZOOM_MAX - ZOOM_MIN);
	lut_zoom_val = -1.0f;
}

static void set_focus_from_x(int x)
{
	if (focus_track.w <= 0 || vcm_fd < 0) return;
	float frac = (float)(x - focus_track.x) / (float)focus_track.w;
	if (frac < 0.0f) frac = 0.0f;
	if (frac > 1.0f) frac = 1.0f;
	manual_focus = 1;
	af_state = AF_IDLE;		/* no AF / continuous AF while focusing by hand */
	vcm_set_pos((int)(frac * 1023.0f + 0.5f));
}

static void zoom_step(float d)
{
	zoom_val += d;
	if (zoom_val < ZOOM_MIN) zoom_val = ZOOM_MIN;
	if (zoom_val > ZOOM_MAX) zoom_val = ZOOM_MAX;
	lut_zoom_val = -1.0f;
}

static void do_shutter_now(void);
static void do_shutter(void)
{
	if (countdown_end_ms) {			/* second tap cancels the self-timer */
		countdown_end_ms = 0;
		show_toast("Timer cancelled", 1000);
		return;
	}
	if (timer_s && !rec_active && !(video_mode && rec_state == REC_FINISHING) &&
	    !(!video_mode && enc_pid > 0) && streaming) {
		start_countdown();
		return;
	}
	do_shutter_now();
}

static void do_shutter_now(void)
{
	if (video_mode) {
		if (rec_active) rec_stop();
		else rec_start();
		return;
	}
	if (enc_pid > 0) {
		show_toast("Saving the previous photo...", 1200);
		return;
	}
	if (!streaming) {
		show_toast("Camera not ready", 1200);
		return;
	}
	flash_until_ms = now_ms() + 100;
	play_shutter();
	if (max_res_still)
		capture_photo_maxres();
	else
		capture_pending = 1;
}

/* the stream size follows the mode (1080p rear video): restart when it changed */
static void restart_for_mode(void)
{
	uint32_t w, h;
	mode_size(cur_cam, &w, &h);
	if (streaming && (cam_w != w || cam_h != h) && cam_start_mode(cur_cam) < 0)
		show_toast("Camera unavailable - retrying", 2500);
}

static void do_video_res(void)
{
	if (rec_active) { show_toast("Stop the recording first", 1500); return; }
	video_1080 = !video_1080;
	restart_for_mode();
	show_toast(cam_w >= 1920 ? "Video: FHD 1080p" : "Video: HD 720p", 1200);
	settings_save();
}

static void do_mode_toggle(void)
{
	if (rec_active) {
		show_toast("Stop the recording first", 1500);
		return;
	}
	video_mode = !video_mode;
	restart_for_mode();
	show_toast(!video_mode ? "Mode: Photo" : cam_w >= 1920 ? "Mode: Video (1080p30)" : "Mode: Video (720p30)", 1200);
	settings_save();
}

static void do_flip(void)
{
	int prev = cur_cam, next = cur_cam == CAM_FRONT ? CAM_REAR : CAM_FRONT;

	if (rec_active) {
		show_toast("Stop the recording first", 1500);
		return;
	}
	af_state = AF_IDLE;
	zoom_val = 1.0f;
	lut_zoom_val = -1.0f;
	if (cam_start_mode(next) < 0) {
		if (cam_start_mode(prev) == 0)
			show_toast(next == CAM_FRONT ? "Front camera unavailable" : "Rear camera unavailable", 2500);
	}	settings_save();
}

static void handle_tap(int x, int y)
{
	if (cam_busy) return;
	if (hit(btn_close, x, y)) {
		quit_flag = 1;
	} else if (hit(btn_shutter, x, y)) {
		do_shutter();
	} else if (hit(btn_mode, x, y)) {
		do_mode_toggle();
	} else if (hit(btn_flip, x, y)) {
		do_flip();
	} else if (hit(btn_timer, x, y)) {
		timer_s = timer_s == 0 ? 3 : timer_s == 3 ? 10 : 0;
		countdown_end_ms = 0;
		show_toast(timer_s ? (timer_s == 3 ? "Self-timer: 3 s" : "Self-timer: 10 s") : "Self-timer off", 1000);
		settings_save();
	} else if (hit(btn_grid, x, y)) {
		grid_on = !grid_on;
		settings_save();
	} else if (btn_thumb.w && hit(btn_thumb, x, y)) {
		open_last_media();
	} else if (video_mode && hit(btn_res, x, y)) {
		do_video_res();
	} else if (!video_mode && hit(btn_res, x, y)) {
		max_res_still = !max_res_still;
		show_toast(max_res_still ? "Still: MAX resolution" : "Still: 720p fast", 1200);
		settings_save();
	} else if (hit(btn_zoom, x, y)) {
		/* tap zoom badge to reset to 1.0x (or bump to 2.0x if already at 1.0x) */
		zoom_val = (zoom_val > 1.05f) ? 1.0f : 2.0f;
		lut_zoom_val = -1.0f;
	} else if (hit(btn_zminus, x, y)) {
		zoom_step(-0.5f);
	} else if (hit(btn_zplus, x, y)) {
		zoom_step(0.5f);
	} else if (hit(zoom_track, x, y)) {
		zoom_dragging = 1;
		set_zoom_from_x(x);
	} else if (cur_cam == CAM_REAR && focus_track.w > 0 && hit(focus_track, x, y)) {
		focus_dragging = 1;
		set_focus_from_x(x);
	} else if (cur_cam == CAM_REAR && hit(btn_af, x, y)) {
		manual_focus = 0;		/* AF / AUTO: back to autofocus */
		af_start(0, 0);
	} else if (cur_cam == CAM_REAR && hit(prev_rect, x, y)) {
		int fx, fy;

		preview_to_src(x - prev_rect.x, y - prev_rect.y, &fx, &fy);
		af_disp_x = x; af_disp_y = y;
		caf_hold_until_ms = now_ms() + 10000;
		manual_focus = 0;
		af_start(fx, fy);
	}
}

/* ---------- Wayland listeners ---------- */
static void xdg_ping(void *d, struct xdg_wm_base *wm, uint32_t s) { (void)d; xdg_wm_base_pong(wm, s); }
static const struct xdg_wm_base_listener wm_l = { .ping = xdg_ping };

static void xs_cfg(void *d, struct xdg_surface *xs, uint32_t s)
{
	(void)d;
	xdg_surface_ack_configure(xs, s);
	configured = 1;
	render_ui(NULL);
}
static const struct xdg_surface_listener xs_l = { .configure = xs_cfg };

static void tl_cfg(void *d, struct xdg_toplevel *tl, int32_t w, int32_t h, struct wl_array *st)
{
	(void)d; (void)tl; (void)st;
	if (w > 0 && h > 0) { win_w = w; win_h = h; }
}
static void tl_close(void *d, struct xdg_toplevel *tl) { (void)d; (void)tl; quit_flag = 1; }
static const struct xdg_toplevel_listener tl_l = { .configure = tl_cfg, .close = tl_close };

static void touch_down(void *d, struct wl_touch *t, uint32_t s, uint32_t tm, struct wl_surface *sf,
		       int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)s; (void)tm; (void)sf;
	int ix = wl_fixed_to_int(x), iy = wl_fixed_to_int(y);
	if (hit(zoom_track, ix, iy)) {
		zoom_dragging = 1;
		zoom_touch_id = id;
		set_zoom_from_x(ix);
		return;
	}
	if (cur_cam == CAM_REAR && focus_track.w > 0 && hit(focus_track, ix, iy)) {
		focus_dragging = 1;
		focus_touch_id = id;
		set_focus_from_x(ix);
		return;
	}
	handle_tap(ix, iy);
}
static void touch_up(void *d, struct wl_touch *t, uint32_t s, uint32_t tm, int32_t id)
{
	(void)d; (void)t; (void)s; (void)tm;
	if (id == zoom_touch_id) { zoom_dragging = 0; zoom_touch_id = -1; }
	if (id == focus_touch_id) { focus_dragging = 0; focus_touch_id = -1; }
}
static void touch_mot(void *d, struct wl_touch *t, uint32_t tm, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)d; (void)t; (void)tm; (void)y;
	if (zoom_dragging && id == zoom_touch_id)
		set_zoom_from_x(wl_fixed_to_int(x));
	if (focus_dragging && id == focus_touch_id)
		set_focus_from_x(wl_fixed_to_int(x));
}
static void touch_frame(void *d, struct wl_touch *t) { (void)d;(void)t; }
static void touch_cancel(void *d, struct wl_touch *t) { (void)d;(void)t; zoom_dragging = 0; zoom_touch_id = -1; focus_dragging = 0; focus_touch_id = -1; }
static const struct wl_touch_listener touch_l = {
	.down = touch_down, .up = touch_up, .motion = touch_mot,
	.frame = touch_frame, .cancel = touch_cancel,
};

static int ptr_x, ptr_y;
static void ptr_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y)
{ (void)d;(void)p;(void)s;(void)sf; ptr_x = wl_fixed_to_int(x); ptr_y = wl_fixed_to_int(y); }
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)d;(void)p;(void)s;(void)sf; ptr_down = 0; zoom_dragging = 0; }
static void ptr_mot(void *d, struct wl_pointer *p, uint32_t tm, wl_fixed_t x, wl_fixed_t y)
{
	(void)d;(void)p;(void)tm;
	ptr_x = wl_fixed_to_int(x); ptr_y = wl_fixed_to_int(y);
	if (ptr_down && zoom_dragging) set_zoom_from_x(ptr_x);
	if (ptr_down && focus_dragging) set_focus_from_x(ptr_x);
}
static void ptr_btn(void *d, struct wl_pointer *p, uint32_t s, uint32_t tm, uint32_t b, uint32_t st)
{
	(void)d;(void)p;(void)s;(void)tm;
	if (b == BTN_LEFT) {
		if (st == WL_POINTER_BUTTON_STATE_PRESSED) {
			ptr_down = 1;
			handle_tap(ptr_x, ptr_y);
		} else {
			ptr_down = 0;
			zoom_dragging = 0;
			focus_dragging = 0;
		}
	}
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t tm, uint32_t ax, wl_fixed_t v) { (void)d;(void)p;(void)tm;(void)ax;(void)v; }
static const struct wl_pointer_listener ptr_l = {
	.enter = ptr_enter, .leave = ptr_leave, .motion = ptr_mot, .button = ptr_btn, .axis = ptr_axis,
};

static void kbd_keymap(void *d, struct wl_keyboard *k, uint32_t f, int32_t fd, uint32_t sz) { (void)d;(void)k;(void)f;(void)sz; close(fd); }
static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *ks) { (void)d;(void)k;(void)s;(void)sf;(void)ks; }
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) { (void)d;(void)k;(void)s;(void)sf; }
static void kbd_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t tm, uint32_t key, uint32_t st)
{
	(void)d;(void)k;(void)s;(void)tm;
	if (st != WL_KEYBOARD_KEY_STATE_PRESSED) return;
	if (cam_busy) return;
	if (key == KEY_ESC || key == KEY_Q) quit_flag = 1;
	else if (key == KEY_SPACE || key == KEY_ENTER || key == KEY_CAMERA ||
		 key == KEY_VOLUMEUP || key == KEY_VOLUMEDOWN) {
		do_shutter();
	} else if (key == KEY_V) {
		do_mode_toggle();
	} else if (key == KEY_F) {
		do_flip();
	} else if (key == KEY_R && !video_mode) {
		max_res_still = !max_res_still;
		show_toast(max_res_still ? "Still: MAX resolution" : "Still: 720p fast", 1200);
		settings_save();
	} else if (key == KEY_G) {
		grid_on = !grid_on;
		settings_save();
	} else if (key == KEY_T) {
		timer_s = timer_s == 0 ? 3 : timer_s == 3 ? 10 : 0;
		settings_save();
	}
	else if (key == KEY_EQUAL || key == KEY_KPPLUS) { zoom_val += 0.2f; if (zoom_val > ZOOM_MAX) zoom_val = ZOOM_MAX; lut_zoom_val = -1.0f; }
	else if (key == KEY_MINUS || key == KEY_KPMINUS) { zoom_val -= 0.2f; if (zoom_val < ZOOM_MIN) zoom_val = ZOOM_MIN; lut_zoom_val = -1.0f; }
	else if (key == KEY_A && cur_cam == CAM_REAR) af_start(0, 0);
}
static void kbd_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dp, uint32_t lt, uint32_t lk, uint32_t gp) { (void)d;(void)k;(void)s;(void)dp;(void)lt;(void)lk;(void)gp; }
static void kbd_rep(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) { (void)d;(void)k;(void)r;(void)dl; }
static const struct wl_keyboard_listener kbd_l = {
	.keymap = kbd_keymap, .enter = kbd_enter, .leave = kbd_leave,
	.key = kbd_key, .modifiers = kbd_mods, .repeat_info = kbd_rep,
};

static void seat_caps(void *d, struct wl_seat *st, uint32_t caps)
{
	(void)d;
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) {
		touch = wl_seat_get_touch(st);
		wl_touch_add_listener(touch, &touch_l, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
		pointer = wl_seat_get_pointer(st);
		wl_pointer_add_listener(pointer, &ptr_l, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !kbd) {
		kbd = wl_seat_get_keyboard(st);
		wl_keyboard_add_listener(kbd, &kbd_l, NULL);
	}
}
static void seat_name(void *d, struct wl_seat *st, const char *n) { (void)d;(void)st;(void)n; }
static const struct wl_seat_listener seat_l = { .capabilities = seat_caps, .name = seat_name };

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
			 int32_t subpixel, const char *make, const char *model, int32_t transform)
{
	(void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model;
	disp_rot = (transform & 3) * 90;	/* flipped transforms: ignore the flip */
	lut_rot = -1;
}
static void out_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r)
{ (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
static void out_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void out_scale(void *d, struct wl_output *o, int32_t f) { (void)d; (void)o; (void)f; }
static const struct wl_output_listener out_l = {
	.geometry = out_geometry, .mode = out_mode, .done = out_done, .scale = out_scale,
};
static struct wl_output *output;

static void reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver)
{
	(void)d; (void)ver;
	if (!strcmp(iface, wl_compositor_interface.name))
		comp = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
	else if (!strcmp(iface, wl_shm_interface.name))
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm_base, &wm_l, NULL);
	} else if (!strcmp(iface, wl_seat_interface.name)) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
		wl_seat_add_listener(seat, &seat_l, NULL);
	} else if (!strcmp(iface, wl_subcompositor_interface.name)) {
		subcomp = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
	} else if (!strcmp(iface, wp_viewporter_interface.name)) {
		viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
	} else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name)) {
		dmabuf = wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, ver < 3 ? ver : 3);
	} else if (!strcmp(iface, zwp_idle_inhibit_manager_v1_interface.name)) {
		idle_mgr = wl_registry_bind(reg, name, &zwp_idle_inhibit_manager_v1_interface, 1);
	} else if (!strcmp(iface, wl_output_interface.name) && !output) {
		output = wl_registry_bind(reg, name, &wl_output_interface, ver < 2 ? ver : 2);
		wl_output_add_listener(output, &out_l, NULL);
	}
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d;(void)r;(void)n; }
static const struct wl_registry_listener reg_l = { .global = reg_global, .global_remove = reg_remove };

static void on_sig(int s) { (void)s; quit_flag = 1; }

int main(int argc, char **argv)
{
	int print_fps = 0;
	settings_load();
	find_last_media();
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--front")) cur_cam = CAM_FRONT;
		else if (!strcmp(argv[i], "--rear")) cur_cam = CAM_REAR;
		else if (!strcmp(argv[i], "--fps")) print_fps = 1;
	}
	struct sigaction sa = { .sa_handler = on_sig };	/* no SA_RESTART: wake the loop */
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	if (ae_max_exp_get() == REC_MAX_EXP_US)	/* left over from a crash */
		ae_max_exp_set(0);

	font_init();
	discover_devices();

	dpy = wl_display_connect(NULL);
	if (!dpy) { fprintf(stderr, "milux-camera: no Wayland display\n"); return 1; }
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_l, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !wm_base) { fprintf(stderr, "milux-camera: missing Wayland globals\n"); return 1; }

	surf = wl_compositor_create_surface(comp);
	xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, surf);
	xdg_surface_add_listener(xdg_surf, &xs_l, NULL);
	toplevel = xdg_surface_get_toplevel(xdg_surf);
	xdg_toplevel_add_listener(toplevel, &tl_l, NULL);
	xdg_toplevel_set_title(toplevel, "Camera");
	xdg_toplevel_set_app_id(toplevel, "milux-camera");
	for (int i = 0; i < MAX_BUFS; i++) gbufs[i].fd = -1;
	/*
	 * GPU preview (the camera buffers straight to the compositor) needs Mesa with nouveau
	 * dmabuf plane offsets (MiLux 0019). Opt-in for now: when the compositor drops such a
	 * three-plane buffer (camera closed or killed), Mesa can free its resource twice and
	 * sway crashes (pipe_resource_destroy in dri2_destroy_image). The CPU preview gives
	 * the compositor plain shm buffers; recording still hands the dma-bufs to the encoder.
	 */
	gpu_preview = getenv("MILUX_CAMERA_GPU") != NULL && getenv("MILUX_CAMERA_CPU") == NULL;
	if (gpu_preview && subcomp && viewporter && dmabuf) {
		vsurf = wl_compositor_create_surface(comp);
		vsub = wl_subcompositor_get_subsurface(subcomp, vsurf, surf);
		wl_subsurface_place_below(vsub, surf);
		wl_subsurface_set_desync(vsub);
		vport = wp_viewporter_get_viewport(viewporter, vsurf);
	} else {
		gpu_preview = 0;
	}
	wl_surface_commit(surf);
	wl_display_roundtrip(dpy);

	cam_start_mode(cur_cam);
	if (cur_cam == CAM_REAR) af_start(0, 0);

	int wl_fd = wl_display_get_fd(dpy);
	uint64_t last_frame_ms = now_ms(), restart_at_ms = 0;
	int restarts = 0, have_frame = 0;
	if (!streaming)
		restart_at_ms = now_ms() + 2000;	/* camera failed to open: retry */
	while (!quit_flag) {
		check_encoder();
		rec_poll();

		/* Wayland: a broken connection ends the app (cleanly) */
		int wl_dead = 0;
		while (wl_display_prepare_read(dpy) != 0) {
			if (wl_display_dispatch_pending(dpy) < 0) { wl_dead = 1; break; }
		}
		if (wl_dead) break;
		if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
			wl_display_cancel_read(dpy);
			break;
		}

		struct pollfd pfds[3] = {
			{ .fd = wl_fd, .events = POLLIN },
			{ .fd = vfd, .events = POLLIN },
			{ .fd = rec_sock, .events = POLLIN },	/* < 0: ignored by poll() */
		};
		int nfds = 3;
		int r = poll(pfds, nfds, 33);
		if (pfds[2].revents & POLLIN)
			rec_sock_poll();
		if (r > 0 && (pfds[0].revents & (POLLIN | POLLERR | POLLHUP))) {
			if (wl_display_read_events(dpy) < 0 || wl_display_dispatch_pending(dpy) < 0)
				break;
		} else {
			wl_display_cancel_read(dpy);
		}
		uint64_t tnow = now_ms();
		if (countdown_end_ms && tnow >= countdown_end_ms) {
			countdown_end_ms = 0;
			do_shutter_now();
		}

		/* camera watchdog: no frames for 2.5 s, or a device error -> restart */
		int cam_err = vfd >= 0 && (pfds[1].revents & (POLLERR | POLLHUP)) &&
			      !(pfds[1].revents & POLLIN);
		if (streaming && !cam_busy && (cam_err || tnow - last_frame_ms > 2500) && !restart_at_ms) {
			fprintf(stderr, "milux-camera: camera %s, restarting\n",
				cam_err ? "error" : "stalled");
			cam_stop();
			restart_at_ms = tnow + (restarts < 3 ? 300 : 3000);
			show_toast("Camera not responding, restarting...", 2500);
		}
		if (!streaming && !restart_at_ms && !cam_busy)
			restart_at_ms = tnow + 1500;
		if (restart_at_ms && tnow >= restart_at_ms && !cam_busy) {
			restart_at_ms = 0;
			restarts++;
			if (cam_start_mode(cur_cam) == 0) {
				last_frame_ms = now_ms();
			} else {
				restart_at_ms = tnow + (restarts < 5 ? 1000 : 5000);
				show_toast("Camera unavailable - retrying", 2500);
			}
		}

		/* keep the UI alive (toasts, REC timer, errors) when frames don't come */
		if (tnow - last_ui_ms >= 250 && (tnow - last_frame_ms > 300 || !streaming)) {
			last_ui_ms = tnow;
			render_ui(gpu_preview ? NULL : (have_frame ? cached_frame : NULL));
		}

		if (vfd >= 0 && (pfds[1].revents & POLLIN)) {
			struct v4l2_buffer buf = {
				.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
				.memory = V4L2_MEMORY_MMAP,
			};
			if (xioctl(vfd, VIDIOC_DQBUF, &buf) == 0) {
				int held = 0;
				if (buf.index >= n_vbufs) {
					continue;
				}
				if (buf.flags & V4L2_BUF_FLAG_ERROR)
					buf.bytesused = 0;	/* corrupt frame: drop, requeue */
				if (buf.bytesused > 0) {
					last_frame_ms = now_ms();
					restarts = 0;
				}
				if (buf.bytesused > 0 && gpu_preview) {
					const uint8_t *src = vbufs[buf.index].ptr;
					int caf = caf_wants_frame();
					int need_cpu = af_state == AF_COARSE || af_state == AF_FINE ||
						       rec_active || capture_pending || caf;
					/* only recording: one copy, straight into the recorder's slot (the
					 * camera buffer is uncached; a second 3 MB pass costs the frame rate) */
					int rec_only = rec_active && !capture_pending && !caf && !rec_thumb_pending &&
						       af_state != AF_COARSE && af_state != AF_FINE;
					if (rec_active && rec_sock >= 0) {
						/* the encoder takes this buffer itself (GPU tiler) */
						if (rec_inflight < 0 && buf.index < MAX_BUFS &&
						    venc_send(VENC_FRAME, buf.index, 0, -1) == 0) {
							rec_hold[buf.index] = 1;
							rec_inflight = (int)buf.index;
						}
						if (rec_only)
							need_cpu = 0;
					} else if (rec_only) {
						rec_feed_frame(src, buf.bytesused);
						need_cpu = 0;
					}
					if (need_cpu && cached_frame) {
						size_t cp = buf.bytesused < cached_frame_cap ? buf.bytesused : cached_frame_cap;
						memcpy(cached_frame, src, cp);
						src = cached_frame;
					}
					if (need_cpu) {
						af_feed_frame(src);
						if (caf)
							caf_feed_frame(src);
						if (rec_sock < 0)
							rec_feed_frame(src, buf.bytesused);
						if (rec_thumb_pending) {
							rec_thumb_pending = 0;
							make_thumb(src, cam_w, cam_h, cam_stride);
						}
					}
					if (capture_pending) {
						capture_pending = 0;
						save_i420_to_jpeg(src, buf.bytesused, cam_w, cam_h, cam_stride);
					}
					held = gpu_show(buf.index);
					uint64_t tn = now_ms();
					int busy_ui = af_state == AF_COARSE || af_state == AF_FINE ||
						      tn < af_lock_until_ms || tn < toast_until_ms ||
						      tn < flash_until_ms || zoom_dragging || focus_dragging ||
						      countdown_end_ms;
					/* recording alone: the REC badge blinks at 2 Hz, 4 redraws a second do */
					if (tn - last_ui_ms >= (busy_ui ? 66u : rec_active ? 250u : 500u)) {
						last_ui_ms = tn;
						render_ui(NULL);
					}
				} else if (buf.bytesused > 0 && rec_active && rec_sock >= 0 &&
					   (frame_count % 3) && !capture_pending && !rec_thumb_pending &&
					   af_state != AF_COARSE && af_state != AF_FINE) {
					/* recording through the GPU tiler with the CPU preview: the encoder
					 * gets every frame (below), the screen every third one (~10 fps), so
					 * copying and scaling frames doesn't hold up the capture */
				} else if (buf.bytesused > 0) {
					const uint8_t *src = vbufs[buf.index].ptr;
					if (cached_frame) {
						size_t cp = buf.bytesused < cached_frame_cap ? buf.bytesused : cached_frame_cap;
						memcpy(cached_frame, src, cp);
						src = cached_frame;
						have_frame = 1;
					}
					af_feed_frame(src);
					if (caf_wants_frame())
						caf_feed_frame(src);
					if (rec_sock < 0)
						rec_feed_frame(src, buf.bytesused);
					if (rec_thumb_pending) {
						rec_thumb_pending = 0;
						make_thumb(src, cam_w, cam_h, cam_stride);
					}
					if (capture_pending) {
						capture_pending = 0;
						save_i420_to_jpeg(src, buf.bytesused, cam_w, cam_h, cam_stride);
					}
					last_ui_ms = now_ms();
					render_ui(src);
				}
				if (rec_active && rec_sock >= 0 && !gpu_preview && rec_inflight < 0 &&
				    buf.bytesused > 0 && buf.index < MAX_BUFS &&
				    venc_send(VENC_FRAME, buf.index, 0, -1) == 0) {
					rec_hold[buf.index] = 1;
					rec_inflight = (int)buf.index;
				}
				if (!held && !(buf.index < MAX_BUFS && rec_hold[buf.index]) &&
				    xioctl(vfd, VIDIOC_QBUF, &buf) < 0)
					fprintf(stderr, "milux-camera: QBUF failed: %s\n", strerror(errno));
				frame_count++;
				uint64_t t = now_ms();
				if (t - fps_t0_ms >= 500) {
					cur_fps = frame_count * 1000.0f / (float)(t - fps_t0_ms);
					if (print_fps)
						fprintf(stderr, "cam=%s bggr=%d cached=%d fps=%.1f\n",
							cur_cam == CAM_REAR ? "rear" : "front", rear_bggr_flipped,
							cached_bufs, cur_fps);
					frame_count = 0;
					fps_t0_ms = t;
				}
			} else if (errno != EAGAIN) {
				fprintf(stderr, "milux-camera: DQBUF failed: %s\n", strerror(errno));
				last_frame_ms = 0;		/* let the watchdog restart it */
			}
		}
	}

	rec_shutdown();
	settings_save();
	cam_stop();
	vcm_close();
	if (enc_pid > 0) {
		waitpid(enc_pid, NULL, 0);	/* a JPEG takes well under a second */
		unlink(enc_raw_path);
	}
	rec_idle_inhibit(0);
	shm_destroy();
	free(cached_frame);
	free(rec_slot);
	free(sx_lut);
	free(sy_lut);
	free(rx_lut);
	free(ry_lut);
	free(font_data);
	if (toplevel) xdg_toplevel_destroy(toplevel);
	if (xdg_surf) xdg_surface_destroy(xdg_surf);
	if (surf) wl_surface_destroy(surf);
	wl_display_disconnect(dpy);
	return 0;
}
