#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/vm_sockets.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_backend_vpp.h>

#include "proto.h"

#define LOCAL_MAX_SURFACES 256
#define LOCAL_MAX_BUFFERS  1024
#define LOCAL_MAX_IMAGES   256

struct local_surface {
    bool used;
    uint32_t host_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t uv_offset;
    uint32_t fourcc;
    uint64_t shm_offset;
    uint64_t shm_size;
};

struct local_buffer {
    bool used;
    bool is_image_buf;
    bool is_shm_direct;
    uint32_t local_id;
    uint32_t host_id;
    VAContextID ctx_id;
    VABufferType type;
    uint32_t size;
    uint32_t num_elements;
    uint64_t shm_offset;
    uint8_t *local_data;
};

struct local_image {
    bool used;
    VASurfaceID surf_id;
    VABufferID buf_id;
    bool derived;
    VAImage image;
};

struct avm_drv {
    pthread_mutex_t mu;
    int vsock_fd;
    uint8_t *shm;
    uint64_t shm_size;
    uint64_t slice_cursor;
    char vendor[128];

    struct local_surface surfs[LOCAL_MAX_SURFACES];
    struct local_buffer bufs[LOCAL_MAX_BUFFERS];
    struct local_image imgs[LOCAL_MAX_IMAGES];
    uint32_t next_buf_id;
    uint32_t next_img_id;
};

static ssize_t read_all(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r == 0) return 0;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t r = write(fd, p + sent, n - sent);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)r;
    }
    return 0;
}

/* Must be called with drv->mu held */
static VAStatus avm_rpc(struct avm_drv *drv, uint32_t cmd,
                        const void *req, uint32_t req_len,
                        void *rsp, uint32_t rsp_cap, uint32_t *out_len) {
    struct avm_hdr h = {
        .magic = AVM_MAGIC,
        .cmd = cmd,
        .status = 0,
        .payload = req_len,
    };
    if (write_all(drv->vsock_fd, &h, sizeof(h)) < 0)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    if (req_len > 0 && write_all(drv->vsock_fd, req, req_len) < 0)
        return VA_STATUS_ERROR_OPERATION_FAILED;

    if (read_all(drv->vsock_fd, &h, sizeof(h)) <= 0 || h.magic != AVM_MAGIC)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    if (h.payload > 0) {
        if (h.payload <= rsp_cap && rsp) {
            if (read_all(drv->vsock_fd, rsp, h.payload) <= 0)
                return VA_STATUS_ERROR_OPERATION_FAILED;
        } else {
            uint8_t sink[4096];
            uint32_t left = h.payload;
            while (left > 0) {
                uint32_t chunk = left > sizeof(sink) ? sizeof(sink) : left;
                if (read_all(drv->vsock_fd, sink, chunk) <= 0)
                    return VA_STATUS_ERROR_OPERATION_FAILED;
                left -= chunk;
            }
        }
    }
    if (out_len) *out_len = h.payload;
    return (VAStatus)h.status;
}

static int open_ivshmem_bar2(uint8_t **out_ptr, uint64_t *out_size) {
    DIR *dir = opendir("/sys/bus/pci/devices");
    if (!dir) return -1;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char p[512], tmp[64];
        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/vendor", de->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (!fgets(tmp, sizeof(tmp), f)) { fclose(f); continue; }
        fclose(f);
        if (strtoul(tmp, NULL, 16) != 0x1af4) continue;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/device", de->d_name);
        f = fopen(p, "r");
        if (!f) continue;
        if (!fgets(tmp, sizeof(tmp), f)) { fclose(f); continue; }
        fclose(f);
        if (strtoul(tmp, NULL, 16) != 0x1110) continue;

        snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/resource2_wc", de->d_name);
        struct stat st;
        if (stat(p, &st) < 0 || st.st_size == 0) {
            snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/resource2", de->d_name);
            if (stat(p, &st) < 0 || st.st_size == 0) continue;
        }
        int fd = open(p, O_RDWR);
        if (fd < 0) {
            fprintf(stderr, "aurora-virt: open %s failed: %s\n", p, strerror(errno));
            continue;
        }
        void *addr = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (addr == MAP_FAILED) {
            fprintf(stderr, "aurora-virt: mmap %s failed: %s\n", p, strerror(errno));
            continue;
        }
        closedir(dir);
        *out_ptr = addr;
        *out_size = (uint64_t)st.st_size;
        return 0;
    }
    closedir(dir);
    return -1;
}

static struct local_surface *get_surf(struct avm_drv *drv, VASurfaceID id) {
    if (id == VA_INVALID_SURFACE) return NULL;
    for (int i = 0; i < LOCAL_MAX_SURFACES; i++) {
        if (drv->surfs[i].used && drv->surfs[i].host_id == id)
            return &drv->surfs[i];
    }
    return NULL;
}

static struct local_buffer *get_buf(struct avm_drv *drv, VABufferID id) {
    for (int i = 0; i < LOCAL_MAX_BUFFERS; i++) {
        if (drv->bufs[i].used && drv->bufs[i].local_id == id)
            return &drv->bufs[i];
    }
    return NULL;
}

static struct local_image *get_img(struct avm_drv *drv, VAImageID id) {
    for (int i = 0; i < LOCAL_MAX_IMAGES; i++) {
        if (drv->imgs[i].used && drv->imgs[i].image.image_id == id)
            return &drv->imgs[i];
    }
    return NULL;
}

static VAStatus avm_QueryConfigProfiles(VADriverContextP ctx, VAProfile *profiles, int *num_profiles) {
    struct avm_drv *drv = ctx->pDriverData;
    int32_t tmp[64];
    uint32_t len = 0;
    pthread_mutex_lock(&drv->mu);
    VAStatus st = avm_rpc(drv, AVM_CMD_QUERY_PROFILES, NULL, 0, tmp, sizeof(tmp), &len);
    pthread_mutex_unlock(&drv->mu);
    if (st != VA_STATUS_SUCCESS) return st;
    int n = (int)(len / sizeof(int32_t));
    for (int i = 0; i < n; i++) profiles[i] = (VAProfile)tmp[i];
    *num_profiles = n;
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_QueryConfigEntrypoints(VADriverContextP ctx, VAProfile profile,
                                           VAEntrypoint *entrypoints, int *num_entrypoints) {
    struct avm_drv *drv = ctx->pDriverData;
    struct avm_query_ep_req req = { .profile = (int32_t)profile };
    int32_t tmp[16];
    uint32_t len = 0;
    pthread_mutex_lock(&drv->mu);
    VAStatus st = avm_rpc(drv, AVM_CMD_QUERY_ENTRYPOINTS, &req, sizeof(req), tmp, sizeof(tmp), &len);
    pthread_mutex_unlock(&drv->mu);
    if (st != VA_STATUS_SUCCESS) return st;
    int n = (int)(len / sizeof(int32_t));
    for (int i = 0; i < n; i++) entrypoints[i] = (VAEntrypoint)tmp[i];
    *num_entrypoints = n;
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_GetConfigAttributes(VADriverContextP ctx, VAProfile profile,
                                        VAEntrypoint entrypoint, VAConfigAttrib *attrib_list,
                                        int num_attribs) {
    struct avm_drv *drv = ctx->pDriverData;
    if (num_attribs < 0 || num_attribs > 32) return VA_STATUS_ERROR_INVALID_PARAMETER;
    uint8_t rbuf[sizeof(struct avm_get_cfg_attrs_req) + 32 * sizeof(struct avm_attr)];
    struct avm_get_cfg_attrs_req *req = (void *)rbuf;
    req->profile = profile;
    req->entrypoint = entrypoint;
    req->num_attribs = num_attribs;
    req->_pad = 0;
    struct avm_attr *in = (void *)(rbuf + sizeof(*req));
    for (int i = 0; i < num_attribs; i++) {
        in[i].type = attrib_list[i].type;
        in[i].value = attrib_list[i].value;
    }
    struct avm_attr out[32];
    uint32_t len = 0;
    pthread_mutex_lock(&drv->mu);
    VAStatus st = avm_rpc(drv, AVM_CMD_GET_CONFIG_ATTRS, rbuf,
                          (uint32_t)(sizeof(*req) + num_attribs * sizeof(struct avm_attr)),
                          out, sizeof(out), &len);
    pthread_mutex_unlock(&drv->mu);
    if (st != VA_STATUS_SUCCESS) return st;
    for (int i = 0; i < num_attribs; i++) attrib_list[i].value = out[i].value;
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_CreateConfig(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint,
                                 VAConfigAttrib *attrib_list, int num_attribs, VAConfigID *config_id) {
    struct avm_drv *drv = ctx->pDriverData;
    if (num_attribs < 0 || num_attribs > 32) return VA_STATUS_ERROR_INVALID_PARAMETER;
    uint8_t rbuf[sizeof(struct avm_create_cfg_req) + 32 * sizeof(struct avm_attr)];
    struct avm_create_cfg_req *req = (void *)rbuf;
    req->profile = profile;
    req->entrypoint = entrypoint;
    req->num_attribs = num_attribs;
    req->_pad = 0;
    struct avm_attr *in = (void *)(rbuf + sizeof(*req));
    for (int i = 0; i < num_attribs; i++) {
        in[i].type = attrib_list[i].type;
        in[i].value = attrib_list[i].value;
    }
    struct avm_create_cfg_rsp rsp;
    uint32_t len = 0;
    pthread_mutex_lock(&drv->mu);
    VAStatus st = avm_rpc(drv, AVM_CMD_CREATE_CONFIG, rbuf,
                          (uint32_t)(sizeof(*req) + num_attribs * sizeof(struct avm_attr)),
                          &rsp, sizeof(rsp), &len);
    pthread_mutex_unlock(&drv->mu);
    if (st == VA_STATUS_SUCCESS) *config_id = rsp.config_id;
    return st;
}

static VAStatus avm_DestroyConfig(VADriverContextP ctx, VAConfigID config_id) {
    struct avm_drv *drv = ctx->pDriverData;
    struct avm_id_req req = { .id = config_id };
    pthread_mutex_lock(&drv->mu);
    VAStatus st = avm_rpc(drv, AVM_CMD_DESTROY_CONFIG, &req, sizeof(req), NULL, 0, NULL);
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static VAStatus avm_QueryConfigAttributes(VADriverContextP ctx, VAConfigID config_id,
                                          VAProfile *profile, VAEntrypoint *entrypoint,
                                          VAConfigAttrib *attrib_list, int *num_attribs) {
    (void)ctx; (void)config_id; (void)profile; (void)entrypoint; (void)attrib_list;
    if (num_attribs) *num_attribs = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_QuerySurfaceAttributes(VADriverContextP ctx, VAConfigID config,
                                           VASurfaceAttrib *attrib_list, unsigned int *num_attribs) {
    (void)ctx; (void)config;
    if (!attrib_list) {
        *num_attribs = 7;
        return VA_STATUS_SUCCESS;
    }
    unsigned int cap = *num_attribs;
    unsigned int n = 0;
    if (n < cap) {
        attrib_list[n].type = VASurfaceAttribPixelFormat;
        attrib_list[n].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
        attrib_list[n].value.type = VAGenericValueTypeInteger;
        attrib_list[n].value.value.i = VA_FOURCC_NV12;
        n++;
    }
    if (n < cap) {
        attrib_list[n].type = VASurfaceAttribPixelFormat;
        attrib_list[n].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
        attrib_list[n].value.type = VAGenericValueTypeInteger;
        attrib_list[n].value.value.i = VA_FOURCC_P010;
        n++;
    }
    if (n < cap) {
        attrib_list[n].type = VASurfaceAttribMemoryType;
        attrib_list[n].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
        attrib_list[n].value.type = VAGenericValueTypeInteger;
        attrib_list[n].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
        n++;
    }
    if (n < cap) {
        attrib_list[n].type = VASurfaceAttribMinWidth;
        attrib_list[n].flags = VA_SURFACE_ATTRIB_GETTABLE;
        attrib_list[n].value.type = VAGenericValueTypeInteger;
        attrib_list[n].value.value.i = 64;
        n++;
    }
    if (n < cap) {
        attrib_list[n].type = VASurfaceAttribMinHeight;
        attrib_list[n].flags = VA_SURFACE_ATTRIB_GETTABLE;
        attrib_list[n].value.type = VAGenericValueTypeInteger;
        attrib_list[n].value.value.i = 64;
        n++;
    }
    if (n < cap) {
        attrib_list[n].type = VASurfaceAttribMaxWidth;
        attrib_list[n].flags = VA_SURFACE_ATTRIB_GETTABLE;
        attrib_list[n].value.type = VAGenericValueTypeInteger;
        attrib_list[n].value.value.i = 4096;
        n++;
    }
    if (n < cap) {
        attrib_list[n].type = VASurfaceAttribMaxHeight;
        attrib_list[n].flags = VA_SURFACE_ATTRIB_GETTABLE;
        attrib_list[n].value.type = VAGenericValueTypeInteger;
        attrib_list[n].value.value.i = 4096;
        n++;
    }
    *num_attribs = n;
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_CreateSurfaces2(VADriverContextP ctx, unsigned int format,
                                    unsigned int width, unsigned int height,
                                    VASurfaceID *surfaces, unsigned int num_surfaces,
                                    VASurfaceAttrib *attrib_list, unsigned int num_attribs) {
    struct avm_drv *drv = ctx->pDriverData;
    if (num_surfaces == 0 || num_surfaces > AVM_MAX_SURFACES)
        return VA_STATUS_ERROR_INVALID_PARAMETER;

    uint32_t usage_hint = 0;
    uint32_t fourcc = (format == VA_RT_FORMAT_YUV420_10) ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    for (unsigned int i = 0; attrib_list && i < num_attribs; i++) {
        if (attrib_list[i].type == VASurfaceAttribUsageHint &&
            attrib_list[i].value.type == VAGenericValueTypeInteger)
            usage_hint = (uint32_t)attrib_list[i].value.value.i;
        else if (attrib_list[i].type == VASurfaceAttribPixelFormat &&
                 attrib_list[i].value.type == VAGenericValueTypeInteger)
            fourcc = (uint32_t)attrib_list[i].value.value.i;
    }

    struct avm_create_surfs_req req = {
        .width = width,
        .height = height,
        .format = format,
        .num_surfaces = num_surfaces,
        .config_id = 0,
        .fourcc = fourcc,
        .usage_hint = usage_hint,
        ._pad = 0,
    };
    struct avm_surf_info out[AVM_MAX_SURFACES];
    uint32_t len = 0;
    pthread_mutex_lock(&drv->mu);
    VAStatus st = avm_rpc(drv, AVM_CMD_CREATE_SURFACES, &req, sizeof(req), out, sizeof(out), &len);
    if (st == VA_STATUS_SUCCESS) {
        for (unsigned int i = 0; i < num_surfaces; i++) {
            int slot = -1;
            for (int k = 0; k < LOCAL_MAX_SURFACES; k++) {
                if (!drv->surfs[k].used) { slot = k; break; }
            }
            if (slot < 0) {
                pthread_mutex_unlock(&drv->mu);
                return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
            }
            drv->surfs[slot].used = true;
            drv->surfs[slot].host_id = out[i].va_id;
            drv->surfs[slot].width = out[i].width;
            drv->surfs[slot].height = out[i].height;
            drv->surfs[slot].pitch = out[i].pitch;
            drv->surfs[slot].uv_offset = out[i].uv_offset;
            drv->surfs[slot].fourcc = out[i].fourcc;
            drv->surfs[slot].shm_offset = out[i].shm_offset;
            drv->surfs[slot].shm_size = out[i].shm_size;
            surfaces[i] = out[i].va_id; /* 1:1 host ID so codec pic-params need zero patching! */
        }
    }
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static VAStatus avm_CreateSurfaces(VADriverContextP ctx, int width, int height, int format,
                                   int num_surfaces, VASurfaceID *surfaces) {
    return avm_CreateSurfaces2(ctx, (unsigned int)format, (unsigned int)width,
                               (unsigned int)height, surfaces, (unsigned int)num_surfaces, NULL, 0);
}

static VAStatus avm_DestroySurfaces(VADriverContextP ctx, VASurfaceID *surfaces, int num_surfaces) {
    struct avm_drv *drv = ctx->pDriverData;
    if (num_surfaces <= 0 || num_surfaces > (int)AVM_MAX_SURFACES)
        return VA_STATUS_SUCCESS;
    uint8_t rbuf[sizeof(struct avm_destroy_surfs_req) + AVM_MAX_SURFACES * sizeof(uint32_t)];
    struct avm_destroy_surfs_req *req = (void *)rbuf;
    uint32_t *ids = (void *)(rbuf + sizeof(*req));
    uint32_t cnt = 0;
    pthread_mutex_lock(&drv->mu);
    for (int i = 0; i < num_surfaces; i++) {
        struct local_surface *s = get_surf(drv, surfaces[i]);
        if (s) {
            ids[cnt++] = s->host_id;
            s->used = false;
        }
    }
    req->num_surfaces = cnt;
    VAStatus st = cnt > 0 ? avm_rpc(drv, AVM_CMD_DESTROY_SURFACES, rbuf,
                                    (uint32_t)(sizeof(*req) + cnt * sizeof(uint32_t)),
                                    NULL, 0, NULL) : VA_STATUS_SUCCESS;
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static VAStatus avm_CreateContext(VADriverContextP ctx, VAConfigID config_id,
                                  int picture_width, int picture_height, int flag,
                                  VASurfaceID *render_targets, int num_render_targets,
                                  VAContextID *context) {
    struct avm_drv *drv = ctx->pDriverData;
    if (num_render_targets < 0 || num_render_targets > (int)AVM_MAX_SURFACES)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    uint8_t rbuf[sizeof(struct avm_create_ctx_req) + AVM_MAX_SURFACES * sizeof(uint32_t)];
    struct avm_create_ctx_req *req = (void *)rbuf;
    req->config_id = config_id;
    req->width = picture_width;
    req->height = picture_height;
    req->flag = flag;
    req->num_render_targets = (uint32_t)num_render_targets;
    uint32_t *rts = (void *)(rbuf + sizeof(*req));
    pthread_mutex_lock(&drv->mu);
    for (int i = 0; i < num_render_targets; i++) {
        struct local_surface *s = get_surf(drv, render_targets[i]);
        rts[i] = s ? s->host_id : 0;
    }
    struct avm_create_ctx_rsp rsp;
    uint32_t len = 0;
    VAStatus st = avm_rpc(drv, AVM_CMD_CREATE_CONTEXT, rbuf,
                          (uint32_t)(sizeof(*req) + num_render_targets * sizeof(uint32_t)),
                          &rsp, sizeof(rsp), &len);
    pthread_mutex_unlock(&drv->mu);
    if (st == VA_STATUS_SUCCESS) *context = rsp.context_id;
    return st;
}

static VAStatus avm_DestroyContext(VADriverContextP ctx, VAContextID context) {
    struct avm_drv *drv = ctx->pDriverData;
    struct avm_id_req req = { .id = context };
    pthread_mutex_lock(&drv->mu);
    VAStatus st = avm_rpc(drv, AVM_CMD_DESTROY_CONTEXT, &req, sizeof(req), NULL, 0, NULL);
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static int alloc_buf_slot(struct avm_drv *drv) {
    for (int i = 0; i < LOCAL_MAX_BUFFERS; i++) {
        if (!drv->bufs[i].used) return i;
    }
    return -1;
}

static VAStatus push_buf_to_host(struct avm_drv *drv, struct local_buffer *b) {
    size_t total = (size_t)b->size * (size_t)b->num_elements;
    if (b->type == VASliceDataBufferType && total > 0 && total <= AVM_SLICE_ARENA_SIZE) {
        uint64_t off = avm_align_up(drv->slice_cursor, 64);
        if (off + total > AVM_SLICE_ARENA_SIZE) off = 0;
        memcpy(drv->shm + off, b->local_data, total);
        drv->slice_cursor = off + total;
        struct avm_create_buf_req req = {
            .context_id = b->ctx_id,
            .type = b->type,
            .size = b->size,
            .num_elements = b->num_elements,
            .in_shm = 1,
            .shm_offset = off,
        };
        struct avm_create_buf_rsp rsp;
        uint32_t len = 0;
        VAStatus st = avm_rpc(drv, AVM_CMD_CREATE_BUFFER, &req, sizeof(req), &rsp, sizeof(rsp), &len);
        if (st == VA_STATUS_SUCCESS) b->host_id = rsp.buffer_id;
        return st;
    }
    /* Serialize VAProcPipelineParameterBufferType rects inline (no guest pointers!) */
    if (b->type == VAProcPipelineParameterBufferType && b->local_data &&
        total >= sizeof(VAProcPipelineParameterBuffer)) {
        const VAProcPipelineParameterBuffer *pp = (const void *)b->local_data;
        uint32_t mask = (pp->surface_region ? 1u : 0u) | (pp->output_region ? 2u : 0u);
        size_t extra = sizeof(uint32_t) +
                       (pp->surface_region ? sizeof(VARectangle) : 0) +
                       (pp->output_region ? sizeof(VARectangle) : 0);
        size_t rsz = sizeof(struct avm_create_buf_req) + sizeof(*pp) + extra;
        uint8_t *rbuf = malloc(rsz);
        if (!rbuf) return VA_STATUS_ERROR_ALLOCATION_FAILED;
        struct avm_create_buf_req *req = (void *)rbuf;
        memset(req, 0, sizeof(*req));
        req->context_id = b->ctx_id;
        req->type = b->type;
        req->size = sizeof(*pp);
        req->num_elements = 1;
        size_t pos = sizeof(*req);
        VAProcPipelineParameterBuffer clean = *pp;
        clean.surface_region = NULL;
        clean.output_region = NULL;
        clean.filters = NULL;
        clean.num_filters = 0;
        clean.forward_references = NULL;
        clean.num_forward_references = 0;
        clean.backward_references = NULL;
        clean.num_backward_references = 0;
        clean.additional_outputs = NULL;
        clean.num_additional_outputs = 0;
        clean.blend_state = NULL;
        clean.output_hdr_metadata = NULL;
        memcpy(rbuf + pos, &clean, sizeof(clean)); pos += sizeof(clean);
        memcpy(rbuf + pos, &mask, sizeof(mask)); pos += sizeof(mask);
        if (pp->surface_region) { memcpy(rbuf + pos, pp->surface_region, sizeof(VARectangle)); pos += sizeof(VARectangle); }
        if (pp->output_region) { memcpy(rbuf + pos, pp->output_region, sizeof(VARectangle)); pos += sizeof(VARectangle); }
        struct avm_create_buf_rsp rsp;
        uint32_t len = 0;
        VAStatus st = avm_rpc(drv, AVM_CMD_CREATE_BUFFER, rbuf, (uint32_t)rsz, &rsp, sizeof(rsp), &len);
        free(rbuf);
        if (st == VA_STATUS_SUCCESS) b->host_id = rsp.buffer_id;
        return st;
    }
    size_t rsz = sizeof(struct avm_create_buf_req) + total;
    uint8_t *rbuf = malloc(rsz);
    if (!rbuf) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    struct avm_create_buf_req *req = (void *)rbuf;
    memset(req, 0, sizeof(*req));
    req->context_id = b->ctx_id;
    req->type = b->type;
    req->size = b->size;
    req->num_elements = b->num_elements;
    if (total > 0 && b->local_data) memcpy(rbuf + sizeof(*req), b->local_data, total);
    struct avm_create_buf_rsp rsp;
    uint32_t len = 0;
    VAStatus st = avm_rpc(drv, AVM_CMD_CREATE_BUFFER, rbuf, (uint32_t)rsz, &rsp, sizeof(rsp), &len);
    free(rbuf);
    if (st == VA_STATUS_SUCCESS) b->host_id = rsp.buffer_id;
    return st;
}

static VAStatus avm_CreateBuffer(VADriverContextP ctx, VAContextID context, VABufferType type,
                                 unsigned int size, unsigned int num_elements, void *data,
                                 VABufferID *buf_id) {
    struct avm_drv *drv = ctx->pDriverData;
    size_t total = (size_t)size * (size_t)num_elements;
    pthread_mutex_lock(&drv->mu);
    int idx = alloc_buf_slot(drv);
    if (idx < 0) {
        pthread_mutex_unlock(&drv->mu);
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    struct local_buffer *b = &drv->bufs[idx];
    memset(b, 0, sizeof(*b));
    b->used = true;
    b->ctx_id = context;
    b->type = type;
    b->size = size;
    b->num_elements = num_elements;
    if (total > 0) {
        b->local_data = malloc(total);
        if (!b->local_data) {
            b->used = false;
            pthread_mutex_unlock(&drv->mu);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        if (data) memcpy(b->local_data, data, total);
    }
    if (data) {
        VAStatus st = push_buf_to_host(drv, b);
        if (st != VA_STATUS_SUCCESS) {
            free(b->local_data);
            b->used = false;
            pthread_mutex_unlock(&drv->mu);
            return st;
        }
        b->local_id = b->host_id; /* 1:1 with host VABufferID so coded_buf inside pic-params matches! */
    } else if (type == VAEncCodedBufferType) {
        /* Host must allocate the coded buffer before RenderPicture references it */
        struct avm_create_buf_req req;
        memset(&req, 0, sizeof(req));
        req.context_id = context;
        req.type = type;
        req.size = size;
        req.num_elements = num_elements;
        struct avm_create_buf_rsp rsp;
        uint32_t len = 0;
        VAStatus st = avm_rpc(drv, AVM_CMD_CREATE_BUFFER, &req, sizeof(req), &rsp, sizeof(rsp), &len);
        if (st != VA_STATUS_SUCCESS) {
            free(b->local_data);
            b->used = false;
            pthread_mutex_unlock(&drv->mu);
            return st;
        }
        b->host_id = rsp.buffer_id;
        b->local_id = rsp.buffer_id; /* 1:1 with host VABufferID */
    } else {
        b->local_id = 0x40000000u | (++drv->next_buf_id);
    }
    *buf_id = (VABufferID)b->local_id;
    pthread_mutex_unlock(&drv->mu);
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_BufferSetNumElements(VADriverContextP ctx, VABufferID buf_id, unsigned int num_elements) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_buffer *b = get_buf(drv, buf_id);
    if (!b) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_BUFFER; }
    b->num_elements = num_elements;
    pthread_mutex_unlock(&drv->mu);
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_MapBuffer(VADriverContextP ctx, VABufferID buf_id, void **pbuf) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_buffer *b = get_buf(drv, buf_id);
    if (!b) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_BUFFER; }
    if (b->is_shm_direct) {
        /* ZERO-COPY: hand FFmpeg the direct pointer into the ivshmem BAR where apple-avd wrote! */
        *pbuf = drv->shm + b->shm_offset;
    } else if (b->type == VAEncCodedBufferType && b->host_id) {
        /* Pull encoded bitstream from host coded buffer and rebuild a guest-local VACodedBufferSegment */
        struct avm_id_req req = { .id = b->host_id };
        size_t cap = sizeof(struct avm_coded_buf_rsp) + (size_t)b->size * (size_t)b->num_elements + 4096;
        uint8_t *tmp = malloc(cap);
        if (!tmp) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_ALLOCATION_FAILED; }
        uint32_t len = 0;
        VAStatus st = avm_rpc(drv, AVM_CMD_READ_CODED_BUF, &req, sizeof(req), tmp, (uint32_t)cap, &len);
        if (st != VA_STATUS_SUCCESS || len < sizeof(struct avm_coded_buf_rsp)) {
            free(tmp);
            pthread_mutex_unlock(&drv->mu);
            return st != VA_STATUS_SUCCESS ? st : VA_STATUS_ERROR_OPERATION_FAILED;
        }
        struct avm_coded_buf_rsp *rsp = (void *)tmp;
        free(b->local_data);
        b->local_data = malloc(sizeof(VACodedBufferSegment) + rsp->size);
        if (!b->local_data) {
            free(tmp);
            pthread_mutex_unlock(&drv->mu);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        VACodedBufferSegment *seg = (void *)b->local_data;
        memset(seg, 0, sizeof(*seg));
        seg->size = rsp->size;
        seg->bit_offset = rsp->bit_offset;
        seg->status = rsp->status;
        seg->buf = b->local_data + sizeof(VACodedBufferSegment);
        seg->next = NULL;
        if (rsp->size > 0)
            memcpy(seg->buf, tmp + sizeof(*rsp), rsp->size);
        free(tmp);
        *pbuf = seg;
    } else {
        *pbuf = b->local_data;
    }
    pthread_mutex_unlock(&drv->mu);
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_UnmapBuffer(VADriverContextP ctx, VABufferID buf_id) {
    (void)ctx; (void)buf_id;
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_DestroyBuffer(VADriverContextP ctx, VABufferID buf_id) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_buffer *b = get_buf(drv, buf_id);
    if (!b) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_BUFFER; }
    VAStatus st = VA_STATUS_SUCCESS;
    if (!b->is_image_buf && b->host_id) {
        struct avm_id_req req = { .id = b->host_id };
        st = avm_rpc(drv, AVM_CMD_DESTROY_BUFFER, &req, sizeof(req), NULL, 0, NULL);
    }
    if (!b->is_shm_direct) free(b->local_data);
    b->used = false;
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static VAStatus avm_BeginPicture(VADriverContextP ctx, VAContextID context, VASurfaceID render_target) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_surface *s = get_surf(drv, render_target);
    if (!s) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_SURFACE; }
    struct avm_begin_pic_req req = { .context_id = context, .render_target = s->host_id };
    VAStatus st = avm_rpc(drv, AVM_CMD_BEGIN_PICTURE, &req, sizeof(req), NULL, 0, NULL);
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static VAStatus avm_RenderPicture(VADriverContextP ctx, VAContextID context,
                                  VABufferID *buffers, int num_buffers) {
    struct avm_drv *drv = ctx->pDriverData;
    if (num_buffers < 0 || num_buffers > 64) return VA_STATUS_ERROR_INVALID_PARAMETER;
    uint8_t rbuf[sizeof(struct avm_render_pic_req) + 64 * sizeof(uint32_t)];
    struct avm_render_pic_req *req = (void *)rbuf;
    uint32_t *hids = (void *)(rbuf + sizeof(*req));
    pthread_mutex_lock(&drv->mu);
    for (int i = 0; i < num_buffers; i++) {
        struct local_buffer *b = get_buf(drv, buffers[i]);
        if (!b) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_BUFFER; }
        if (!b->host_id) {
            VAStatus st = push_buf_to_host(drv, b);
            if (st != VA_STATUS_SUCCESS) { pthread_mutex_unlock(&drv->mu); return st; }
        }
        hids[i] = b->host_id;
    }
    req->context_id = context;
    req->num_buffers = (uint32_t)num_buffers;
    VAStatus st = avm_rpc(drv, AVM_CMD_RENDER_PICTURE, rbuf,
                          (uint32_t)(sizeof(*req) + num_buffers * sizeof(uint32_t)),
                          NULL, 0, NULL);
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static VAStatus avm_EndPicture(VADriverContextP ctx, VAContextID context) {
    struct avm_drv *drv = ctx->pDriverData;
    struct avm_end_pic_req req = { .context_id = context };
    pthread_mutex_lock(&drv->mu);
    VAStatus st = avm_rpc(drv, AVM_CMD_END_PICTURE, &req, sizeof(req), NULL, 0, NULL);
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static VAStatus avm_SyncSurface(VADriverContextP ctx, VASurfaceID render_target) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_surface *s = get_surf(drv, render_target);
    if (!s) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_SURFACE; }
    struct avm_id_req req = { .id = s->host_id };
    VAStatus st = avm_rpc(drv, AVM_CMD_SYNC_SURFACE, &req, sizeof(req), NULL, 0, NULL);
    pthread_mutex_unlock(&drv->mu);
    return st;
}

static VAStatus avm_QuerySurfaceStatus(VADriverContextP ctx, VASurfaceID render_target,
                                       VASurfaceStatus *status) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_surface *s = get_surf(drv, render_target);
    if (!s) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_SURFACE; }
    struct avm_id_req req = { .id = s->host_id };
    struct avm_surf_status_rsp rsp;
    uint32_t len = 0;
    VAStatus st = avm_rpc(drv, AVM_CMD_QUERY_SURFACE_STATUS, &req, sizeof(req), &rsp, sizeof(rsp), &len);
    pthread_mutex_unlock(&drv->mu);
    if (st == VA_STATUS_SUCCESS) *status = (VASurfaceStatus)rsp.surf_status;
    return st;
}

static VAStatus avm_QueryImageFormats(VADriverContextP ctx, VAImageFormat *format_list, int *num_formats) {
    (void)ctx;
    memset(&format_list[0], 0, sizeof(format_list[0]));
    format_list[0].fourcc = VA_FOURCC_NV12;
    format_list[0].byte_order = VA_LSB_FIRST;
    format_list[0].bits_per_pixel = 12;
    memset(&format_list[1], 0, sizeof(format_list[1]));
    format_list[1].fourcc = VA_FOURCC_P010;
    format_list[1].byte_order = VA_LSB_FIRST;
    format_list[1].bits_per_pixel = 24;
    *num_formats = 2;
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_CreateImage(VADriverContextP ctx, VAImageFormat *format,
                                int width, int height, VAImage *image) {
    struct avm_drv *drv = ctx->pDriverData;
    if (format->fourcc != VA_FOURCC_NV12 && format->fourcc != VA_FOURCC_P010)
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    uint32_t bpp = (format->fourcc == VA_FOURCC_P010) ? 2u : 1u;
    uint32_t pitch = avm_align_up((uint32_t)width * bpp, 64);
    uint32_t ah = avm_align_up((uint32_t)height, 2);
    uint32_t sz = pitch * ah * 3 / 2;
    pthread_mutex_lock(&drv->mu);
    int bidx = alloc_buf_slot(drv);
    int iidx = -1;
    for (int i = 0; i < LOCAL_MAX_IMAGES; i++) if (!drv->imgs[i].used) { iidx = i; break; }
    if (bidx < 0 || iidx < 0) {
        pthread_mutex_unlock(&drv->mu);
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    struct local_buffer *b = &drv->bufs[bidx];
    memset(b, 0, sizeof(*b));
    b->used = true; b->is_image_buf = true; b->type = VAImageBufferType;
    b->local_id = 0x40000000u | (++drv->next_buf_id);
    b->size = sz; b->num_elements = 1;
    b->local_data = calloc(1, sz);
    if (!b->local_data) { b->used = false; pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_ALLOCATION_FAILED; }

    struct local_image *im = &drv->imgs[iidx];
    memset(im, 0, sizeof(*im));
    im->used = true;
    im->buf_id = (VABufferID)b->local_id;
    im->image.image_id = (VAImageID)(++drv->next_img_id);
    im->image.format = *format;
    im->image.buf = im->buf_id;
    im->image.width = width;
    im->image.height = height;
    im->image.data_size = sz;
    im->image.num_planes = 2;
    im->image.pitches[0] = pitch;
    im->image.pitches[1] = pitch;
    im->image.offsets[0] = 0;
    im->image.offsets[1] = pitch * ah;
    *image = im->image;
    pthread_mutex_unlock(&drv->mu);
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_DeriveImage(VADriverContextP ctx, VASurfaceID surface, VAImage *image) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_surface *s = get_surf(drv, surface);
    if (!s) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_SURFACE; }
    int bidx = alloc_buf_slot(drv);
    int iidx = -1;
    for (int i = 0; i < LOCAL_MAX_IMAGES; i++) if (!drv->imgs[i].used) { iidx = i; break; }
    if (bidx < 0 || iidx < 0) {
        pthread_mutex_unlock(&drv->mu);
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    struct local_buffer *b = &drv->bufs[bidx];
    memset(b, 0, sizeof(*b));
    b->used = true;
    b->is_image_buf = true;
    b->is_shm_direct = true;
    b->local_id = 0x40000000u | (++drv->next_buf_id);
    b->type = VAImageBufferType;
    b->size = (uint32_t)s->shm_size;
    b->num_elements = 1;
    b->shm_offset = s->shm_offset;

    struct local_image *im = &drv->imgs[iidx];
    memset(im, 0, sizeof(*im));
    im->used = true;
    im->derived = true;
    im->surf_id = surface;
    im->buf_id = (VABufferID)b->local_id;
    im->image.image_id = (VAImageID)(++drv->next_img_id);
    im->image.format.fourcc = s->fourcc ? s->fourcc : VA_FOURCC_NV12;
    im->image.format.byte_order = VA_LSB_FIRST;
    im->image.format.bits_per_pixel = (im->image.format.fourcc == VA_FOURCC_P010) ? 24 : 12;
    im->image.buf = im->buf_id;
    im->image.width = (unsigned short)s->width;
    im->image.height = (unsigned short)s->height;
    im->image.data_size = (unsigned int)s->shm_size;
    im->image.num_planes = 2;
    im->image.pitches[0] = s->pitch;
    im->image.pitches[1] = s->pitch;
    im->image.offsets[0] = 0;
    im->image.offsets[1] = s->uv_offset;
    *image = im->image;
    pthread_mutex_unlock(&drv->mu);
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_DestroyImage(VADriverContextP ctx, VAImageID image) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_image *im = get_img(drv, image);
    if (!im) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_IMAGE; }
    VABufferID bid = im->buf_id;
    im->used = false;
    struct local_buffer *b = get_buf(drv, bid);
    if (b) {
        if (!b->is_shm_direct) free(b->local_data);
        b->used = false;
    }
    pthread_mutex_unlock(&drv->mu);
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_GetImage(VADriverContextP ctx, VASurfaceID surface, int x, int y,
                             unsigned int width, unsigned int height, VAImageID image) {
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_surface *s = get_surf(drv, surface);
    struct local_image *im = get_img(drv, image);
    if (!s || !im) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_PARAMETER; }
    struct local_buffer *b = get_buf(drv, im->buf_id);
    if (!b || !b->local_data) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_BUFFER; }
    uint32_t bpp = (s->fourcc == VA_FOURCC_P010) ? 2u : 1u;
    uint32_t row_bytes = width * bpp;
    uint8_t *src_y = drv->shm + s->shm_offset;
    uint8_t *src_uv = src_y + s->uv_offset;
    uint8_t *dst_y = b->local_data + im->image.offsets[0];
    uint8_t *dst_uv = b->local_data + im->image.offsets[1];
    for (unsigned int r = 0; r < height && (unsigned int)y + r < s->height; r++)
        memcpy(dst_y + r * im->image.pitches[0], src_y + ((unsigned int)y + r) * s->pitch + (unsigned int)x * bpp, row_bytes);
    for (unsigned int r = 0; r < height / 2 && (unsigned int)y / 2 + r < s->height / 2; r++)
        memcpy(dst_uv + r * im->image.pitches[1], src_uv + ((unsigned int)y / 2 + r) * s->pitch + (unsigned int)x * bpp, row_bytes);
    pthread_mutex_unlock(&drv->mu);
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_QuerySubpictureFormats(VADriverContextP ctx, VAImageFormat *f,
                                           unsigned int *flags, unsigned int *n) {
    (void)ctx; (void)f; (void)flags; *n = 0; return VA_STATUS_SUCCESS;
}
static VAStatus avm_QueryDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int *n) {
    (void)ctx; (void)a; *n = 0; return VA_STATUS_SUCCESS;
}
static VAStatus avm_GetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int n) {
    (void)ctx; (void)a; (void)n; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_SetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *a, int n) {
    (void)ctx; (void)a; (void)n; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_PutSurface(VADriverContextP ctx, VASurfaceID s, void *d,
                               short sx, short sy, unsigned short sw, unsigned short sh,
                               short dx, short dy, unsigned short dw, unsigned short dh,
                               VARectangle *c, unsigned int nc, unsigned int fl) {
    (void)ctx;(void)s;(void)d;(void)sx;(void)sy;(void)sw;(void)sh;(void)dx;(void)dy;(void)dw;(void)dh;(void)c;(void)nc;(void)fl;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_SetImagePalette(VADriverContextP ctx, VAImageID img, unsigned char *p) {
    (void)ctx;(void)img;(void)p; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_PutImage(VADriverContextP ctx, VASurfaceID surface, VAImageID image,
                             int src_x, int src_y, unsigned int src_width, unsigned int src_height,
                             int dest_x, int dest_y, unsigned int dest_width, unsigned int dest_height) {
    (void)dest_width; (void)dest_height;
    struct avm_drv *drv = ctx->pDriverData;
    pthread_mutex_lock(&drv->mu);
    struct local_surface *s = get_surf(drv, surface);
    struct local_image *im = get_img(drv, image);
    if (!s || !im) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_PARAMETER; }
    struct local_buffer *b = get_buf(drv, im->buf_id);
    if (!b || !b->local_data) { pthread_mutex_unlock(&drv->mu); return VA_STATUS_ERROR_INVALID_BUFFER; }
    uint32_t bpp = (s->fourcc == VA_FOURCC_P010) ? 2u : 1u;
    uint32_t row_bytes = src_width * bpp;
    uint8_t *dst_y = drv->shm + s->shm_offset;
    uint8_t *dst_uv = dst_y + s->uv_offset;
    uint8_t *src_y_p = b->local_data + im->image.offsets[0];
    uint8_t *src_uv_p = b->local_data + im->image.offsets[1];
    for (unsigned int r = 0; r < src_height && (unsigned int)dest_y + r < s->height; r++)
        memcpy(dst_y + ((unsigned int)dest_y + r) * s->pitch + (unsigned int)dest_x * bpp,
               src_y_p + ((unsigned int)src_y + r) * im->image.pitches[0] + (unsigned int)src_x * bpp,
               row_bytes);
    for (unsigned int r = 0; r < src_height / 2 && (unsigned int)dest_y / 2 + r < s->height / 2; r++)
        memcpy(dst_uv + ((unsigned int)dest_y / 2 + r) * s->pitch + (unsigned int)dest_x * bpp,
               src_uv_p + ((unsigned int)src_y / 2 + r) * im->image.pitches[1] + (unsigned int)src_x * bpp,
               row_bytes);
    pthread_mutex_unlock(&drv->mu);
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_CreateSubpicture(VADriverContextP c, VAImageID i, VASubpictureID *s) {
    (void)c;(void)i;(void)s; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_DestroySubpicture(VADriverContextP c, VASubpictureID s) {
    (void)c;(void)s; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_SetSubpictureImage(VADriverContextP c, VASubpictureID s, VAImageID i) {
    (void)c;(void)s;(void)i; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_SetSubpictureChromakey(VADriverContextP c, VASubpictureID s, unsigned int m1, unsigned int m2, unsigned int k) {
    (void)c;(void)s;(void)m1;(void)m2;(void)k; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_SetSubpictureGlobalAlpha(VADriverContextP c, VASubpictureID s, float a) {
    (void)c;(void)s;(void)a; return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_AssociateSubpicture(VADriverContextP c, VASubpictureID s, VASurfaceID *ts, int nt,
                                        short sx, short sy, unsigned short sw, unsigned short sh,
                                        short dx, short dy, unsigned short dw, unsigned short dh, unsigned int fl) {
    (void)c;(void)s;(void)ts;(void)nt;(void)sx;(void)sy;(void)sw;(void)sh;(void)dx;(void)dy;(void)dw;(void)dh;(void)fl;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus avm_DeassociateSubpicture(VADriverContextP c, VASubpictureID s, VASurfaceID *ts, int nt) {
    (void)c;(void)s;(void)ts;(void)nt; return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus avm_QueryVideoProcFilters(VADriverContextP ctx, VAContextID context,
                                          VAProcFilterType *filters, unsigned int *num_filters) {
    (void)ctx; (void)context; (void)filters;
    if (num_filters) *num_filters = 0;
    return VA_STATUS_SUCCESS;
}
static VAStatus avm_QueryVideoProcFilterCaps(VADriverContextP ctx, VAContextID context,
                                             VAProcFilterType type, void *filter_caps,
                                             unsigned int *num_filter_caps) {
    (void)ctx; (void)context; (void)type; (void)filter_caps;
    if (num_filter_caps) *num_filter_caps = 0;
    return VA_STATUS_SUCCESS;
}
static VAStatus avm_QueryVideoProcPipelineCaps(VADriverContextP ctx, VAContextID context,
                                               VABufferID *filters, unsigned int num_filters,
                                               VAProcPipelineCaps *pipeline_caps) {
    (void)ctx; (void)context; (void)filters; (void)num_filters;
    if (!pipeline_caps) return VA_STATUS_ERROR_INVALID_PARAMETER;
    memset(pipeline_caps, 0, sizeof(*pipeline_caps));
    pipeline_caps->min_input_width = 64;
    pipeline_caps->min_input_height = 64;
    pipeline_caps->max_input_width = 4096;
    pipeline_caps->max_input_height = 4096;
    pipeline_caps->min_output_width = 64;
    pipeline_caps->min_output_height = 64;
    pipeline_caps->max_output_width = 4096;
    pipeline_caps->max_output_height = 4096;
    return VA_STATUS_SUCCESS;
}

static VAStatus avm_Terminate(VADriverContextP ctx) {
    struct avm_drv *drv = ctx->pDriverData;
    if (!drv) return VA_STATUS_SUCCESS;
    pthread_mutex_lock(&drv->mu);
    if (drv->vsock_fd >= 0) {
        avm_rpc(drv, AVM_CMD_TERMINATE, NULL, 0, NULL, 0, NULL);
        close(drv->vsock_fd);
        drv->vsock_fd = -1;
    }
    if (drv->shm && drv->shm != MAP_FAILED) munmap(drv->shm, drv->shm_size);
    for (int i = 0; i < LOCAL_MAX_BUFFERS; i++) {
        if (drv->bufs[i].used && !drv->bufs[i].is_shm_direct)
            free(drv->bufs[i].local_data);
    }
    pthread_mutex_unlock(&drv->mu);
    pthread_mutex_destroy(&drv->mu);
    free(drv);
    ctx->pDriverData = NULL;
    return VA_STATUS_SUCCESS;
}

VAStatus __vaDriverInit_1_22(VADriverContextP ctx) {
    struct avm_drv *drv = calloc(1, sizeof(*drv));
    if (!drv) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    pthread_mutex_init(&drv->mu, NULL);
    drv->vsock_fd = -1;

    if (open_ivshmem_bar2(&drv->shm, &drv->shm_size) < 0) {
        fprintf(stderr, "aurora-virt: could not find/mmap ivshmem-plain BAR2 (1af4:1110)\n");
        free(drv);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("aurora-virt: socket AF_VSOCK");
        munmap(drv->shm, drv->shm_size);
        free(drv);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = VMADDR_CID_HOST;
    addr.svm_port = AVM_VSOCK_PORT;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("aurora-virt: connect vsock host");
        close(fd);
        munmap(drv->shm, drv->shm_size);
        free(drv);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    drv->vsock_fd = fd;

    struct avm_init_rsp rsp;
    uint32_t len = 0;
    VAStatus st = avm_rpc(drv, AVM_CMD_INIT, NULL, 0, &rsp, sizeof(rsp), &len);
    if (st != VA_STATUS_SUCCESS || len < sizeof(rsp)) {
        close(fd);
        munmap(drv->shm, drv->shm_size);
        free(drv);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    snprintf(drv->vendor, sizeof(drv->vendor), "%s", rsp.vendor);
    ctx->version_major = 1;
    ctx->version_minor = 22;
    ctx->max_profiles = (int)rsp.max_profiles;
    ctx->max_entrypoints = (int)rsp.max_entrypoints;
    ctx->max_attributes = (int)rsp.max_attribs;
    ctx->max_image_formats = 2;
    ctx->max_subpic_formats = 1;
    ctx->max_display_attributes = 1;
    ctx->str_vendor = drv->vendor;
    ctx->pDriverData = drv;

    struct VADriverVTable *vt = ctx->vtable;
    vt->vaTerminate = avm_Terminate;
    vt->vaQueryConfigProfiles = avm_QueryConfigProfiles;
    vt->vaQueryConfigEntrypoints = avm_QueryConfigEntrypoints;
    vt->vaGetConfigAttributes = avm_GetConfigAttributes;
    vt->vaCreateConfig = avm_CreateConfig;
    vt->vaDestroyConfig = avm_DestroyConfig;
    vt->vaQueryConfigAttributes = avm_QueryConfigAttributes;
    vt->vaCreateSurfaces = avm_CreateSurfaces;
    vt->vaCreateSurfaces2 = avm_CreateSurfaces2;
    vt->vaDestroySurfaces = avm_DestroySurfaces;
    vt->vaQuerySurfaceAttributes = avm_QuerySurfaceAttributes;
    vt->vaCreateContext = avm_CreateContext;
    vt->vaDestroyContext = avm_DestroyContext;
    vt->vaCreateBuffer = avm_CreateBuffer;
    vt->vaBufferSetNumElements = avm_BufferSetNumElements;
    vt->vaMapBuffer = avm_MapBuffer;
    vt->vaUnmapBuffer = avm_UnmapBuffer;
    vt->vaDestroyBuffer = avm_DestroyBuffer;
    vt->vaBeginPicture = avm_BeginPicture;
    vt->vaRenderPicture = avm_RenderPicture;
    vt->vaEndPicture = avm_EndPicture;
    vt->vaSyncSurface = avm_SyncSurface;
    vt->vaQuerySurfaceStatus = avm_QuerySurfaceStatus;
    vt->vaPutSurface = avm_PutSurface;
    vt->vaQueryImageFormats = avm_QueryImageFormats;
    vt->vaCreateImage = avm_CreateImage;
    vt->vaDeriveImage = avm_DeriveImage;
    vt->vaDestroyImage = avm_DestroyImage;
    vt->vaSetImagePalette = avm_SetImagePalette;
    vt->vaGetImage = avm_GetImage;
    vt->vaPutImage = avm_PutImage;
    vt->vaQuerySubpictureFormats = avm_QuerySubpictureFormats;
    vt->vaCreateSubpicture = avm_CreateSubpicture;
    vt->vaDestroySubpicture = avm_DestroySubpicture;
    vt->vaSetSubpictureImage = avm_SetSubpictureImage;
    vt->vaSetSubpictureChromakey = avm_SetSubpictureChromakey;
    vt->vaSetSubpictureGlobalAlpha = avm_SetSubpictureGlobalAlpha;
    vt->vaAssociateSubpicture = avm_AssociateSubpicture;
    vt->vaDeassociateSubpicture = avm_DeassociateSubpicture;
    vt->vaQueryDisplayAttributes = avm_QueryDisplayAttributes;
    vt->vaGetDisplayAttributes = avm_GetDisplayAttributes;
    vt->vaSetDisplayAttributes = avm_SetDisplayAttributes;
    if (ctx->vtable_vpp) {
        ctx->vtable_vpp->version = VA_DRIVER_VTABLE_VPP_VERSION;
        ctx->vtable_vpp->vaQueryVideoProcFilters = avm_QueryVideoProcFilters;
        ctx->vtable_vpp->vaQueryVideoProcFilterCaps = avm_QueryVideoProcFilterCaps;
        ctx->vtable_vpp->vaQueryVideoProcPipelineCaps = avm_QueryVideoProcPipelineCaps;
    }

    return VA_STATUS_SUCCESS;
}

/* Export init symbols for libva 1.22 (Debian trixie) through 1.24 (jellyfin-ffmpeg / Debian forky) */
VAStatus __vaDriverInit_1_23(VADriverContextP ctx) {
    VAStatus st = __vaDriverInit_1_22(ctx);
    if (st == VA_STATUS_SUCCESS) ctx->version_minor = 23;
    return st;
}

VAStatus __vaDriverInit_1_24(VADriverContextP ctx) {
    VAStatus st = __vaDriverInit_1_22(ctx);
    if (st == VA_STATUS_SUCCESS) ctx->version_minor = 24;
    return st;
}
