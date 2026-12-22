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
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "milux-device.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>

#define MAX_BUFS 4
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
static pid_t rec_pid = -1;
static int rec_fd = -1;
static uint64_t rec_start_ms = 0;
static char rec_out_name[128];
static pthread_t rec_thr;
static pthread_mutex_t rec_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rec_cv = PTHREAD_COND_INITIALIZER;
static uint8_t *rec_slot = NULL;
static size_t rec_slot_cap = 0, rec_slot_len = 0;
static int rec_has_frame = 0, rec_stop_flag = 0;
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
	int fd = open(dev_imx, O_RDWR);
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
	vcm_fd = open(dev_vcm, O_RDWR);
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

static int cam_start(int cam, uint32_t req_w, uint32_t req_h)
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

	vfd = open(path, O_RDWR | O_NONBLOCK);
	if (vfd < 0) {
		show_toast("Failed to open camera", 2500);
		return -1;
	}

	if (cam == CAM_FRONT && have_front_crop) {
		struct v4l2_selection sel = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.target = V4L2_SEL_TGT_CROP,
		};
		if (req_w == 1280 && req_h == 720) {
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
	};
	if (xioctl(vfd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
		show_toast("REQBUFS failed", 2500);
		cam_stop();
		return -1;
	}
	n_vbufs = req.count;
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

	if (gpu_preview && gpu_make_buffers() < 0) {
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

/* ---------- video recording (non-blocking pipe -> ffmpeg H.264 + AAC) ---------- */
static ssize_t write_all(int fd, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	while (n > 0) {
		ssize_t r = write(fd, p, n);
		if (r < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		p += r;
		n -= (size_t)r;
	}
	return 0;
}

static void *rec_writer_thread(void *arg)
{
	(void)arg;
	size_t local_cap = (size_t)rec_w * rec_h * 3 / 2;
	uint8_t *local = malloc(local_cap);
	if (!local) return NULL;

	for (;;) {
		pthread_mutex_lock(&rec_mtx);
		while (!rec_has_frame && !rec_stop_flag)
			pthread_cond_wait(&rec_cv, &rec_mtx);
		if (rec_stop_flag && !rec_has_frame) {
			pthread_mutex_unlock(&rec_mtx);
			break;
		}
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
		pthread_mutex_unlock(&rec_mtx);

		if (rec_fd >= 0 && write_all(rec_fd, local, local_cap) < 0)
			break;
	}
	free(local);
	return NULL;
}

static void rec_feed_frame(const uint8_t *yuv, size_t len)
{
	if (!rec_active) return;
	if (pthread_mutex_trylock(&rec_mtx) != 0) return; /* drop frame rather than stall preview */
	if (!rec_has_frame && rec_slot && len > 0) {
		size_t cp = len < rec_slot_cap ? len : rec_slot_cap;
		memcpy(rec_slot, yuv, cp);
		rec_slot_len = cp;
		rec_has_frame = 1;
		pthread_cond_signal(&rec_cv);
	}
	pthread_mutex_unlock(&rec_mtx);
}

static void rec_stop(void)
{
	if (!rec_active) return;
	rec_active = 0;
	pthread_mutex_lock(&rec_mtx);
	rec_stop_flag = 1;
	pthread_cond_signal(&rec_cv);
	pthread_mutex_unlock(&rec_mtx);
	pthread_join(rec_thr, NULL);
	if (rec_fd >= 0) { close(rec_fd); rec_fd = -1; }
	int st = 0;
	if (rec_pid > 0) {
		waitpid(rec_pid, &st, 0);
		rec_pid = -1;
	}
	if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
		char msg[160];
		snprintf(msg, sizeof(msg), "Saved %s", rec_out_name);
		show_toast(msg, 2400);
	} else {
		show_toast("Video encode failed", 2400);
	}
}

static void rec_start(void)
{
	if (rec_active || !streaming) return;
	const char *home = getenv("HOME");
	if (!home) home = "/tmp";
	char pdir[256], outdir[256];
	snprintf(pdir, sizeof(pdir), "%s/Videos", home);
	mkdir(pdir, 0755);
	snprintf(outdir, sizeof(outdir), "%s/Videos/Camera", home);
	mkdir(outdir, 0755);

	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	snprintf(rec_out_name, sizeof(rec_out_name), "VID_%04d%02d%02d_%02d%02d%02d.mp4",
		 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		 tm.tm_hour, tm.tm_min, tm.tm_sec);
	char outpath[512];
	snprintf(outpath, sizeof(outpath), "%s/%s", outdir, rec_out_name);

	size_t need = (size_t)cam_stride * cam_h * 3 / 2;
	if (need > rec_slot_cap) {
		uint8_t *ns = realloc(rec_slot, need);
		if (!ns) { show_toast("OOM for video", 2000); return; }
		rec_slot = ns;
		rec_slot_cap = need;
	}

	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC) < 0) { show_toast("Pipe failed", 2000); return; }

	rec_w = cam_w; rec_h = cam_h; rec_stride = cam_stride;
	char szbuf[32], vf[160] = "";
	snprintf(szbuf, sizeof(szbuf), "%ux%u", rec_w, rec_h);
	float z = zoom_val;
	int cw = ((int)(rec_w / z)) & ~1;
	int ch = ((int)(rec_h / z)) & ~1;
	int cx = ((int)rec_w - cw) / 2;
	int cy = ((int)rec_h - ch) / 2;
	if (cur_cam == CAM_REAR && rear_bggr_flipped && z > 1.01f)
		snprintf(vf, sizeof(vf), "hflip,vflip,crop=%d:%d:%d:%d,scale=1280:720", cw, ch, cx, cy);
	else if (cur_cam == CAM_REAR && rear_bggr_flipped)
		snprintf(vf, sizeof(vf), "hflip,vflip");
	else if (z > 1.01f)
		snprintf(vf, sizeof(vf), "crop=%d:%d:%d:%d,scale=1280:720", cw, ch, cx, cy);
	if (save_rot_filter()[0]) {
		size_t n = strlen(vf);
		snprintf(vf + n, sizeof(vf) - n, "%s%s", n ? "," : "", save_rot_filter());
	}

	pid_t pid = fork();
	if (pid == 0) {
		dup2(pfd[0], 0);
		close(pfd[0]);
		close(pfd[1]);
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) { dup2(devnull, 1); dup2(devnull, 2); close(devnull); }
		/* Build argv: rawvideo from stdin + PulseAudio mic -> libx264 ultrafast + AAC MP4 */
		const char *argv[64];
		int i = 0;
		argv[i++] = "ffmpeg";
		argv[i++] = "-y";
		argv[i++] = "-use_wallclock_as_timestamps"; argv[i++] = "1";
		argv[i++] = "-f"; argv[i++] = "rawvideo";
		argv[i++] = "-pix_fmt"; argv[i++] = "yuv420p";
		argv[i++] = "-s"; argv[i++] = szbuf;
		argv[i++] = "-r"; argv[i++] = "30";
		argv[i++] = "-i"; argv[i++] = "-";
		argv[i++] = "-f"; argv[i++] = "pulse";
		argv[i++] = "-i"; argv[i++] = "default";
		argv[i++] = "-map"; argv[i++] = "0:v";
		argv[i++] = "-map"; argv[i++] = "1:a";
		if (vf[0]) { argv[i++] = "-vf"; argv[i++] = vf; }
		argv[i++] = "-c:v"; argv[i++] = "libx264";
		argv[i++] = "-preset"; argv[i++] = "ultrafast";
		argv[i++] = "-tune"; argv[i++] = "zerolatency";
		argv[i++] = "-crf"; argv[i++] = "24";
		argv[i++] = "-threads"; argv[i++] = "2";
		argv[i++] = "-c:a"; argv[i++] = "aac";
		argv[i++] = "-b:a"; argv[i++] = "96k";
		argv[i++] = "-ac"; argv[i++] = "1";
		argv[i++] = "-shortest";
		argv[i++] = "-movflags"; argv[i++] = "+faststart";
		argv[i++] = outpath;
		argv[i++] = NULL;
		execvp("ffmpeg", (char *const *)argv);
		_exit(127);
	}
	close(pfd[0]);
	if (pid < 0) { close(pfd[1]); show_toast("Failed to start ffmpeg", 2000); return; }
	rec_pid = pid;
	rec_fd = pfd[1];
	rec_has_frame = 0;
	rec_stop_flag = 0;
	rec_start_ms = now_ms();
	rec_active = 1;
	pthread_create(&rec_thr, NULL, rec_writer_thread, NULL);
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
	const char *home = getenv("HOME");
	if (!home) home = "/tmp";
	char pdir[256], outdir[256], cachedir[256];
	snprintf(pdir, sizeof(pdir), "%s/Pictures", home);
	mkdir(pdir, 0755);
	snprintf(outdir, sizeof(outdir), "%s/Pictures/Camera", home);
	mkdir(outdir, 0755);
	snprintf(pdir, sizeof(pdir), "%s/.cache", home);
	mkdir(pdir, 0755);
	snprintf(cachedir, sizeof(cachedir), "%s/.cache/milux-camera", home);
	mkdir(cachedir, 0755);

	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	snprintf(enc_out_name, sizeof(enc_out_name), "IMG_%04d%02d%02d_%02d%02d%02d.jpg",
		 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		 tm.tm_hour, tm.tm_min, tm.tm_sec);
	char outpath[512];
	snprintf(outpath, sizeof(outpath), "%s/%s", outdir, enc_out_name);
	snprintf(enc_raw_path, sizeof(enc_raw_path), "%s/cap.yuv", cachedir);

	FILE *f = fopen(enc_raw_path, "wb");
	if (!f) { show_toast("Write error", 2000); return; }
	if (stride == w) {
		size_t need = (size_t)w * h * 3 / 2;
		if (need > len) need = len;
		fwrite(data, 1, need, f);
	} else {
		for (uint32_t y = 0; y < h; y++)
			fwrite(data + (size_t)y * stride, 1, w, f);
		uint32_t cw = w / 2, ch = h / 2, cs = stride / 2;
		const uint8_t *u = data + (size_t)stride * h;
		const uint8_t *v = u + (size_t)cs * ch;
		for (uint32_t y = 0; y < ch; y++) fwrite(u + (size_t)y * cs, 1, cw, f);
		for (uint32_t y = 0; y < ch; y++) fwrite(v + (size_t)y * cs, 1, cw, f);
	}
	fclose(f);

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
	}
}

static void capture_photo_maxres(void)
{
	uint32_t rw = max_w[cur_cam];
	uint32_t rh = max_h[cur_cam];
	int saved_cam = cur_cam;
	if (cam_start(saved_cam, rw, rh) == 0) {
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
	}
	cam_start(saved_cam, PREVIEW_W, PREVIEW_H);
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

static int win_w = 1024, win_h = 768;
static int configured, quit_flag;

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

static void gbuf_release(void *data, struct wl_buffer *b)
{
	(void)b;
	struct gpubuf *g = data;
	unsigned idx = (unsigned)(g - gbufs);

	if (!g->held)
		return;
	g->held = 0;
	if (vfd >= 0 && streaming && idx < n_vbufs) {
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

static void gpu_drop_buffers(void)
{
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
	gbufs[idx].held = 1;
	wl_surface_attach(vsurf, gbufs[idx].wb, 0, 0);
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
		snprintf(info, sizeof(info), "%s  %ux%u  %.0f fps",
			 cur_cam == CAM_FRONT ? "FRONT" : "REAR", cam_w, cam_h, cur_fps);
		struct rect badge = { 16, 16, 268, 38 };
		fill_round(badge, 12, 0x000000, 145);
		draw_text_centered(badge, info, 20, 0xf2f2f5);
	}

	btn_close = (struct rect){ fb_w - 64, 16, 48, 38 };
	fill_round(btn_close, 12, 0x000000, 155);
	draw_text_centered(btn_close, "X", 22, 0xf2f2f5);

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

	btn_res = (struct rect){ cx + 78, by + 14, 108, 60 };
	if (!video_mode) {
		fill_round(btn_res, 18, max_res_still ? 0x4f7cff : 0x2c2e36, 255);
		draw_text_centered(btn_res, max_res_still ? (cur_cam == CAM_FRONT ? "5 MP" : "8 MP") : "720p", 20, 0xf2f2f5);
	} else {
		fill_round(btn_res, 18, 0x2c2e36, 190);
		draw_text_centered(btn_res, "MP4", 20, 0xd0d2da);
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

	btn_af = (struct rect){ 24, by + 14, 92, 60 };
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

static void handle_tap(int x, int y)
{
	if (hit(btn_close, x, y)) {
		rec_stop();
		quit_flag = 1;
	} else if (hit(btn_shutter, x, y)) {
		if (video_mode) {
			if (rec_active) rec_stop();
			else rec_start();
		} else {
			flash_until_ms = now_ms() + 100;
			if (max_res_still)
				capture_photo_maxres();
			else
				capture_pending = 1;
		}
	} else if (hit(btn_mode, x, y)) {
		if (rec_active) rec_stop();
		video_mode = !video_mode;
		show_toast(video_mode ? "Mode: Video (720p30 MP4)" : "Mode: Photo", 1200);
	} else if (hit(btn_flip, x, y)) {
		if (rec_active) rec_stop();
		af_state = AF_IDLE;
		zoom_val = 1.0f;
		lut_zoom_val = -1.0f;
		cam_start(cur_cam == CAM_FRONT ? CAM_REAR : CAM_FRONT, PREVIEW_W, PREVIEW_H);
	} else if (!video_mode && hit(btn_res, x, y)) {
		max_res_still = !max_res_still;
		show_toast(max_res_still ? "Still: MAX resolution" : "Still: 720p fast", 1200);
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
	if (key == KEY_ESC || key == KEY_Q) quit_flag = 1;
	else if (key == KEY_SPACE || key == KEY_ENTER) {
		if (video_mode) { if (rec_active) rec_stop(); else rec_start(); }
		else {
			flash_until_ms = now_ms() + 100;
			if (max_res_still) capture_photo_maxres();
			else capture_pending = 1;
		}
	} else if (key == KEY_V) {
		if (rec_active) rec_stop();
		video_mode = !video_mode;
		show_toast(video_mode ? "Mode: Video (720p30 MP4)" : "Mode: Photo", 1200);
	} else if (key == KEY_F) {
		if (rec_active) rec_stop();
		af_state = AF_IDLE; zoom_val = 1.0f; lut_zoom_val = -1.0f;
		cam_start(cur_cam == CAM_FRONT ? CAM_REAR : CAM_FRONT, PREVIEW_W, PREVIEW_H);
	} else if (key == KEY_R) max_res_still = !max_res_still;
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
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--front")) cur_cam = CAM_FRONT;
		else if (!strcmp(argv[i], "--rear")) cur_cam = CAM_REAR;
		else if (!strcmp(argv[i], "--fps")) print_fps = 1;
	}
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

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
	/* GPU preview needs Mesa with nouveau dmabuf plane offsets (MiLux 0019) */
	gpu_preview = getenv("MILUX_CAMERA_CPU") == NULL;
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

	cam_start(cur_cam, PREVIEW_W, PREVIEW_H);
	if (cur_cam == CAM_REAR) af_start(0, 0);

	int wl_fd = wl_display_get_fd(dpy);
	while (!quit_flag) {
		check_encoder();
		while (wl_display_prepare_read(dpy) != 0)
			wl_display_dispatch_pending(dpy);
		wl_display_flush(dpy);

		struct pollfd pfds[2] = {
			{ .fd = wl_fd, .events = POLLIN },
			{ .fd = vfd, .events = POLLIN },
		};
		int nfds = (vfd >= 0) ? 2 : 1;
		int r = poll(pfds, nfds, 33);
		if (r > 0 && (pfds[0].revents & POLLIN)) {
			wl_display_read_events(dpy);
			wl_display_dispatch_pending(dpy);
		} else {
			wl_display_cancel_read(dpy);
		}

		if (vfd >= 0 && (pfds[1].revents & POLLIN)) {
			struct v4l2_buffer buf = {
				.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
				.memory = V4L2_MEMORY_MMAP,
			};
			if (xioctl(vfd, VIDIOC_DQBUF, &buf) == 0) {
				int held = 0;
				if (buf.bytesused > 0 && gpu_preview) {
					const uint8_t *src = vbufs[buf.index].ptr;
					int caf = caf_wants_frame();
					int need_cpu = af_state == AF_COARSE || af_state == AF_FINE ||
						       rec_active || capture_pending || caf;
					if (need_cpu && cached_frame) {
						size_t cp = buf.bytesused < cached_frame_cap ? buf.bytesused : cached_frame_cap;
						memcpy(cached_frame, src, cp);
						src = cached_frame;
					}
					if (need_cpu) {
						af_feed_frame(src);
						if (caf)
							caf_feed_frame(src);
						rec_feed_frame(src, buf.bytesused);
					}
					if (capture_pending) {
						capture_pending = 0;
						save_i420_to_jpeg(src, buf.bytesused, cam_w, cam_h, cam_stride);
					}
					held = gpu_show(buf.index);
					uint64_t tn = now_ms();
					int busy_ui = af_state == AF_COARSE || af_state == AF_FINE ||
						      tn < af_lock_until_ms || tn < toast_until_ms ||
						      tn < flash_until_ms || zoom_dragging || focus_dragging;
					if (tn - last_ui_ms >= (busy_ui ? 66u : 500u)) {
						last_ui_ms = tn;
						render_ui(NULL);
					}
				} else if (buf.bytesused > 0) {
					const uint8_t *src = vbufs[buf.index].ptr;
					if (cached_frame) {
						size_t cp = buf.bytesused < cached_frame_cap ? buf.bytesused : cached_frame_cap;
						memcpy(cached_frame, src, cp);
						src = cached_frame;
					}
					af_feed_frame(src);
					if (caf_wants_frame())
						caf_feed_frame(src);
					rec_feed_frame(src, buf.bytesused);
					if (capture_pending) {
						capture_pending = 0;
						save_i420_to_jpeg(src, buf.bytesused, cam_w, cam_h, cam_stride);
					}
					render_ui(src);
				}
				if (!held)
					xioctl(vfd, VIDIOC_QBUF, &buf);
				frame_count++;
				uint64_t t = now_ms();
				if (t - fps_t0_ms >= 500) {
					cur_fps = frame_count * 1000.0f / (float)(t - fps_t0_ms);
					if (print_fps)
						fprintf(stderr, "cam=%s bggr=%d fps=%.1f\n",
							cur_cam == CAM_REAR ? "rear" : "front", rear_bggr_flipped, cur_fps);
					frame_count = 0;
					fps_t0_ms = t;
				}
			}
		}
	}

	rec_stop();
	cam_stop();
	vcm_close();
	if (enc_pid > 0) waitpid(enc_pid, NULL, 0);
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
