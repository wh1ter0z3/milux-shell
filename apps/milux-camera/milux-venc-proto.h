/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * milux-venc -d: frames as dma-bufs instead of bytes on a pipe.
 *
 * fd 0 is an AF_UNIX SOCK_SEQPACKET socket; every message is one struct
 * venc_msg. The client (the camera) registers each capture buffer once
 * (VENC_BUF, its dma-buf fd attached with SCM_RIGHTS), then sends VENC_FRAME
 * with the buffer index for every new picture and keeps that buffer out of
 * the capture queue until the encoder answers VENC_DONE with the same index.
 * The encoder answers VENC_READY once the GPU and the engine are set up (or
 * VENC_FAIL: the client falls back to raw frames on a pipe). The bitstream
 * still goes to stdout; the encoder paces it at -r frames per second and
 * repeats the last picture when no new one has arrived.
 *
 * Buffers are YU12 (I420), pitch linear: Y w x h at pitch `stride`, then U
 * and V (w/2 x h/2, pitch stride/2) right behind it.
 */
#ifndef MILUX_VENC_PROTO_H
#define MILUX_VENC_PROTO_H

#include <stdint.h>

enum venc_msg_type {
	VENC_BUF = 1,		/* client -> encoder, with an fd */
	VENC_FRAME = 2,		/* client -> encoder */
	VENC_END = 3,		/* client -> encoder: finish and exit */
	VENC_DONE = 4,		/* encoder -> client: buffer idx is free again */
	VENC_READY = 5,		/* encoder -> client */
	VENC_FAIL = 6,		/* encoder -> client */
};

#define VENC_MAX_BUFS 16

struct venc_msg {
	uint32_t type;
	uint32_t idx;		/* capture buffer index, < VENC_MAX_BUFS */
	uint32_t stride;	/* VENC_BUF: luma pitch in bytes */
	uint32_t reserved;
};

#endif
