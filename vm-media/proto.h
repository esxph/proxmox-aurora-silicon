#ifndef AURORA_VM_MEDIA_PROTO_H
#define AURORA_VM_MEDIA_PROTO_H

#include <stdint.h>

#define AVM_MAGIC      0x41564D31u /* "AVM1" */
#define AVM_VSOCK_PORT 5100u
#define AVM_PAGE_SIZE  16384u      /* M4 host page size (16 KiB) */

/* First 32 MiB of ivshmem is a slice-data staging arena (guest writes, host reads). */
#define AVM_SLICE_ARENA_OFF  0u
#define AVM_SLICE_ARENA_SIZE (32u * 1024u * 1024u)
/* Surface pool starts right after slice arena, 16 KiB aligned. */
#define AVM_SURF_ARENA_OFF   AVM_SLICE_ARENA_SIZE

#define AVM_MAX_SURFACES     256u
#define AVM_MAX_BUFFERS      1024u

enum avm_cmd {
    AVM_CMD_INIT = 1,
    AVM_CMD_QUERY_PROFILES,
    AVM_CMD_QUERY_ENTRYPOINTS,
    AVM_CMD_GET_CONFIG_ATTRS,
    AVM_CMD_CREATE_CONFIG,
    AVM_CMD_DESTROY_CONFIG,
    AVM_CMD_QUERY_SURFACE_ATTRS,
    AVM_CMD_CREATE_SURFACES,
    AVM_CMD_DESTROY_SURFACES,
    AVM_CMD_CREATE_CONTEXT,
    AVM_CMD_DESTROY_CONTEXT,
    AVM_CMD_CREATE_BUFFER,
    AVM_CMD_DESTROY_BUFFER,
    AVM_CMD_BEGIN_PICTURE,
    AVM_CMD_RENDER_PICTURE,
    AVM_CMD_END_PICTURE,
    AVM_CMD_SYNC_SURFACE,
    AVM_CMD_QUERY_SURFACE_STATUS,
    AVM_CMD_READ_CODED_BUF,
    AVM_CMD_TERMINATE,
};

struct avm_hdr {
    uint32_t magic;
    uint32_t cmd;
    uint32_t status;   /* VAStatus on reply */
    uint32_t payload;  /* bytes following header */
};

/* INIT reply */
struct avm_init_rsp {
    uint64_t shm_size;
    uint32_t page_size;
    uint32_t max_profiles;
    uint32_t max_entrypoints;
    uint32_t max_attribs;
    uint32_t max_image_formats;
    uint32_t max_subpic_formats;
    uint32_t max_display_attribs;
    uint32_t slice_arena_off;
    uint32_t slice_arena_size;
    uint32_t surf_arena_off;
    uint32_t _pad;
    char vendor[128];
};

struct avm_attr {
    uint32_t type;
    uint32_t value;
};

struct avm_query_ep_req {
    int32_t profile;
};

struct avm_get_cfg_attrs_req {
    int32_t profile;
    int32_t entrypoint;
    int32_t num_attribs;
    int32_t _pad;
    /* followed by struct avm_attr[num_attribs] */
};

struct avm_create_cfg_req {
    int32_t profile;
    int32_t entrypoint;
    int32_t num_attribs;
    int32_t _pad;
    /* followed by struct avm_attr[num_attribs] */
};

struct avm_create_cfg_rsp {
    uint32_t config_id;
};

struct avm_id_req {
    uint32_t id;
};

struct avm_create_surfs_req {
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t num_surfaces;
    uint32_t config_id;  /* 0 = unknown; used to size slot for exact codec/entrypoint */
    uint32_t fourcc;     /* 0 or VA_FOURCC_NV12 / VA_FOURCC_P010 */
    uint32_t usage_hint; /* VA_SURFACE_ATTRIB_USAGE_HINT_* */
    uint32_t _pad;
};

struct avm_surf_info {
    uint32_t va_id;
    uint32_t width;       /* negotiated surface width */
    uint32_t height;      /* negotiated (aligned) surface height */
    uint32_t pitch;       /* bytesperline */
    uint32_t uv_offset;   /* pitch * aligned_height */
    uint32_t fourcc;      /* VA_FOURCC_NV12 */
    uint64_t shm_offset;  /* byte offset inside ivshmem BAR */
    uint64_t shm_size;    /* slot size (16 KiB aligned) */
};

struct avm_destroy_surfs_req {
    uint32_t num_surfaces;
    /* followed by uint32_t ids[num_surfaces] */
};

struct avm_create_ctx_req {
    uint32_t config_id;
    int32_t width;
    int32_t height;
    int32_t flag;
    uint32_t num_render_targets;
    /* followed by uint32_t rt[num_render_targets] */
};

struct avm_create_ctx_rsp {
    uint32_t context_id;
};

struct avm_create_buf_req {
    uint32_t context_id;
    uint32_t type;
    uint32_t size;
    uint32_t num_elements;
    uint32_t in_shm;      /* 1 = payload lives in ivshmem at shm_offset */
    uint32_t _pad;
    uint64_t shm_offset;
    /* if in_shm == 0, followed by size*num_elements raw bytes */
};

struct avm_create_buf_rsp {
    uint32_t buffer_id;
};

struct avm_begin_pic_req {
    uint32_t context_id;
    uint32_t render_target;
};

struct avm_render_pic_req {
    uint32_t context_id;
    uint32_t num_buffers;
    /* followed by uint32_t buffers[num_buffers] */
};

struct avm_end_pic_req {
    uint32_t context_id;
};

struct avm_sync_surf_rsp {
    uint32_t _ok;
};

struct avm_surf_status_rsp {
    uint32_t surf_status;
};

struct avm_coded_buf_rsp {
    uint32_t size;
    uint32_t bit_offset;
    uint32_t status;
    uint32_t _pad;
    /* followed by `size` raw encoded bitstream bytes */
};

static inline uint64_t avm_align_up(uint64_t v, uint64_t a) {
    return (v + a - 1) & ~(a - 1);
}

#endif
