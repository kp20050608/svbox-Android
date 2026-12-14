/* SPDX-License-Identifier: MIT */
/* Shared binary IPC protocol between Android 14 Codec2 HAL (svbox-codec2-service)
 * and HarmonyOS AVCodec Kit hardware decoder bridge (AvcodecBridge / OH_VideoDecoder).
 *
 * Transport: AF_UNIX SOCK_STREAM (/ipc/avcodec.sock) + SCM_RIGHTS shared memfd
 * for zero-socket-copy decoded NV12/I420 video frame transfer. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SVBOX_AVCODEC_MAGIC      0x43564153u /* "SAVC" */
#define SVBOX_AVCODEC_VERSION    1u

/* Codec types */
#define SVBOX_CODEC_AVC          1u /* video/avc (H.264) */
#define SVBOX_CODEC_HEVC         2u /* video/hevc (H.265) */
#define SVBOX_CODEC_VP9          3u /* video/x-vnd.on2.vp9 */
#define SVBOX_CODEC_AV1          4u /* video/av01 */

/* Pixel formats written into shared memfd slots (tightly packed, stride == width) */
#define SVBOX_PIXFMT_NV12        1u /* Y (w*h) + interleaved UV (w*h/2) */
#define SVBOX_PIXFMT_I420        2u /* Y (w*h) + U (w/2*h/2) + V (w/2*h/2) */

/* Shared frame ring geometry (sparse tmpfs/memfd: only touched pages use RAM) */
#define SVBOX_AVCODEC_RING_SLOTS 8u
#define SVBOX_AVCODEC_SLOT_BYTES (16u * 1024u * 1024u) /* 16 MiB/slot -> up to 4K+ */
#define SVBOX_AVCODEC_SHM_BYTES  (SVBOX_AVCODEC_RING_SLOTS * SVBOX_AVCODEC_SLOT_BYTES)

/* Request commands */
#define SVBOX_AVCMD_OPEN         1u
#define SVBOX_AVCMD_DECODE       2u
#define SVBOX_AVCMD_POLL         3u
#define SVBOX_AVCMD_FLUSH        4u
#define SVBOX_AVCMD_CLOSE        5u

/* Input/Output buffer flags */
#define SVBOX_AVFLAG_EOS         (1u << 0)
#define SVBOX_AVFLAG_SYNC        (1u << 1)
#define SVBOX_AVFLAG_CSD         (1u << 2)
#define SVBOX_AVFLAG_RECONFIG    (1u << 3) /* output width/height changed */

/* Maximum decoded frames returned per single DECODE / POLL response */
#define SVBOX_AVCODEC_MAX_BATCH  8u

typedef struct SvboxAvReqHdr {
    uint32_t magic;       /* SVBOX_AVCODEC_MAGIC */
    uint32_t cmd;         /* SVBOX_AVCMD_* */
    uint32_t payload_len; /* bytes following this header */
    uint32_t flags;       /* SVBOX_AVFLAG_* */
    int64_t  pts_us;      /* presentation timestamp (microseconds) */
    uint32_t arg0;        /* OPEN: codec_type; DECODE/POLL: wait_ms */
    uint32_t arg1;        /* OPEN: width */
    uint32_t arg2;        /* OPEN: height */
    uint32_t arg3;        /* OPEN: reserved (0) */
} SvboxAvReqHdr;

typedef struct SvboxAvFrameDesc {
    uint32_t slot_idx;    /* 0..SVBOX_AVCODEC_RING_SLOTS-1 inside shared memfd */
    uint32_t data_bytes;  /* valid YUV bytes at slot_idx * SLOT_BYTES */
    uint32_t width;       /* visible picture width */
    uint32_t height;      /* visible picture height */
    uint32_t stride;      /* Y plane stride (equals width for packed output) */
    uint32_t slice_h;     /* Y plane slice height (equals height for packed output) */
    uint32_t pixfmt;      /* SVBOX_PIXFMT_NV12 or SVBOX_PIXFMT_I420 */
    uint32_t flags;       /* SVBOX_AVFLAG_EOS / RECONFIG */
    int64_t  pts_us;      /* decoded frame presentation timestamp */
} SvboxAvFrameDesc;

typedef struct SvboxAvRespHdr {
    uint32_t magic;       /* SVBOX_AVCODEC_MAGIC */
    int32_t  status;      /* 0 = OK, < 0 = error */
    uint32_t frame_count; /* 0..SVBOX_AVCODEC_MAX_BATCH SvboxAvFrameDesc follow */
    uint32_t is_hw;       /* OPEN: 1 = hardware VPU, 0 = software fallback */
    uint32_t shm_bytes;   /* OPEN: total shared memfd size (passed via SCM_RIGHTS) */
    uint32_t pixfmt;      /* OPEN: negotiated pixel format */
    char     hw_name[40]; /* OPEN: OH_AVCapability_GetName string */
} SvboxAvRespHdr;

#ifdef __cplusplus
}
#endif
