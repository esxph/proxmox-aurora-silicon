#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/udmabuf.h>
#include <linux/videodev2.h>
#include <linux/vm_sockets.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <drm/drm_fourcc.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#include "proto.h"

#ifndef V4L2_PIX_FMT_AV1_FRAME
#define V4L2_PIX_FMT_AV1_FRAME v4l2_fourcc('A', 'V', '1', 'F')
#endif
#ifndef V4L2_PIX_FMT_VP9_FRAME
#define V4L2_PIX_FMT_VP9_FRAME v4l2_fourcc('V', 'P', '9', 'F')
#endif
#ifndef V4L2_PIX_FMT_HEVC_SLICE
#define V4L2_PIX_FMT_HEVC_SLICE v4l2_fourcc('S', '2', '6', '5')
#endif
#ifndef V4L2_PIX_FMT_H264_SLICE
#define V4L2_PIX_FMT_H264_SLICE v4l2_fourcc('S', '2', '6', '4')
#endif

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

struct shm_slot {
    bool used;
    uint64_t offset;
    uint64_t size;
    int dmabuf_fd;   /* udmabuf fd kept for DMA_BUF_IOCTL_SYNC */
    VASurfaceID va_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t uv_offset;
    bool is_encode;
    bool synced_for_cpu;
};

struct client_state {
    int memfd;
    int udma_fd;
    int drm_fd;
    int avd_fd;
    uint8_t *shm;
    uint64_t shm_size;
    VADisplay dpy;
    int max_profiles;
    int max_entrypoints;
    int max_attribs;
    int max_image_formats;
    int max_subpic_formats;
    int max_display_attribs;

    VAProfile last_profile;
    VAEntrypoint last_entrypoint;
    VAConfigID configs[32];
    VAProfile cfg_profiles[32];
    VAEntrypoint cfg_entrypoints[32];
    int num_configs;

    VAContextID contexts[32];
    int num_contexts;

    struct shm_slot slots[AVM_MAX_SURFACES];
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

static int send_reply(int fd, uint32_t cmd, uint32_t status, const void *data, uint32_t len) {
    struct avm_hdr h = {
        .magic = AVM_MAGIC,
        .cmd = cmd,
        .status = status,
        .payload = len,
    };
    if (write_all(fd, &h, sizeof(h)) < 0) return -1;
    if (len > 0 && write_all(fd, data, len) < 0) return -1;
    return 0;
}

static uint32_t profile_to_v4l2(VAProfile prof) {
    switch (prof) {
    case VAProfileNone:
        return 1; /* VPP / scaler via /dev/video17 */
    case VAProfileAV1Profile0:
        return V4L2_PIX_FMT_AV1_FRAME;
    case VAProfileVP9Profile0:
    case VAProfileVP9Profile2:
        return V4L2_PIX_FMT_VP9_FRAME;
    case VAProfileHEVCMain:
    case VAProfileHEVCMain10:
        return V4L2_PIX_FMT_HEVC_SLICE;
    case VAProfileH264ConstrainedBaseline:
    case VAProfileH264Main:
    case VAProfileH264High:
        return V4L2_PIX_FMT_H264_SLICE;
    default:
        return 0;
    }
}

static int query_avd_layout_one(int avd_fd, uint32_t codec_fcc, uint32_t w, uint32_t h,
                                uint32_t *out_w, uint32_t *out_h,
                                uint32_t *out_pitch, uint32_t *out_size) {
    struct v4l2_format fo;
    memset(&fo, 0, sizeof(fo));
    fo.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fo.fmt.pix_mp.width = w;
    fo.fmt.pix_mp.height = h;
    fo.fmt.pix_mp.pixelformat = codec_fcc;
    fo.fmt.pix_mp.num_planes = 1;
    if (ioctl(avd_fd, VIDIOC_S_FMT, &fo) < 0)
        return -errno;

    struct v4l2_format fc;
    memset(&fc, 0, sizeof(fc));
    fc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(avd_fd, VIDIOC_G_FMT, &fc) < 0)
        return -errno;

    *out_w = fc.fmt.pix_mp.width;
    *out_h = fc.fmt.pix_mp.height;
    *out_pitch = fc.fmt.pix_mp.plane_fmt[0].bytesperline;
    *out_size = fc.fmt.pix_mp.plane_fmt[0].sizeimage;
    return 0;
}

static int query_avd_layout(int avd_fd, VAProfile prof, uint32_t w, uint32_t h,
                            uint32_t *out_w, uint32_t *out_h,
                            uint32_t *out_pitch, uint32_t *out_size) {
    uint32_t fcc = profile_to_v4l2(prof);
    if (fcc > 1)
        return query_avd_layout_one(avd_fd, fcc, w, h, out_w, out_h, out_pitch, out_size);

    /* Fallback: take max size across all 4 codecs */
    static const uint32_t all[4] = {
        V4L2_PIX_FMT_AV1_FRAME, V4L2_PIX_FMT_VP9_FRAME,
        V4L2_PIX_FMT_HEVC_SLICE, V4L2_PIX_FMT_H264_SLICE,
    };
    uint32_t best_w = 0, best_h = 0, best_p = 0, best_s = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t tw, th, tp, ts;
        if (query_avd_layout_one(avd_fd, all[i], w, h, &tw, &th, &tp, &ts) == 0) {
            if (ts > best_s) { best_w = tw; best_h = th; best_p = tp; best_s = ts; }
        }
    }
    if (!best_s) return -EINVAL;
    *out_w = best_w; *out_h = best_h; *out_pitch = best_p; *out_size = best_s;
    return 0;
}

/* Simple first-fit allocator inside [AVM_SURF_ARENA_OFF, shm_size) */
static int shm_alloc(struct client_state *cs, uint64_t size, uint64_t *out_off) {
    size = avm_align_up(size, AVM_PAGE_SIZE);
    uint64_t cand = AVM_SURF_ARENA_OFF;
    for (;;) {
        if (cand + size > cs->shm_size)
            return -ENOMEM;
        bool clash = false;
        uint64_t next = cand;
        for (uint32_t i = 0; i < AVM_MAX_SURFACES; i++) {
            if (!cs->slots[i].used) continue;
            uint64_t s = cs->slots[i].offset;
            uint64_t e = s + cs->slots[i].size;
            if (cand < e && cand + size > s) {
                clash = true;
                if (e > next) next = e;
            }
        }
        if (!clash) {
            *out_off = cand;
            return 0;
        }
        cand = avm_align_up(next, AVM_PAGE_SIZE);
    }
}

static struct shm_slot *find_slot_by_va(struct client_state *cs, VASurfaceID id) {
    for (uint32_t i = 0; i < AVM_MAX_SURFACES; i++) {
        if (cs->slots[i].used && cs->slots[i].va_id == id)
            return &cs->slots[i];
    }
    return NULL;
}

static VAProfile find_cfg_profile(struct client_state *cs, VAConfigID id) {
    for (int i = 0; i < cs->num_configs; i++) {
        if (cs->configs[i] == id)
            return cs->cfg_profiles[i];
    }
    return cs->last_profile;
}

static void free_slot(struct client_state *cs, struct shm_slot *s) {
    if (!s->used) return;
    if (s->synced_for_cpu && s->dmabuf_fd >= 0) {
        struct dma_buf_sync syn = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
        ioctl(s->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &syn);
        s->synced_for_cpu = false;
    }
    if (cs->dpy && s->va_id != VA_INVALID_SURFACE) {
        vaDestroySurfaces(cs->dpy, &s->va_id, 1);
    }
    if (s->dmabuf_fd >= 0)
        close(s->dmabuf_fd);
    memset(s, 0, sizeof(*s));
    s->dmabuf_fd = -1;
    s->va_id = VA_INVALID_SURFACE;
}

static void client_cleanup(struct client_state *cs) {
    for (int i = 0; i < cs->num_contexts; i++) {
        vaDestroyContext(cs->dpy, cs->contexts[i]);
    }
    cs->num_contexts = 0;
    for (uint32_t i = 0; i < AVM_MAX_SURFACES; i++) {
        free_slot(cs, &cs->slots[i]);
    }
    for (int i = 0; i < cs->num_configs; i++) {
        vaDestroyConfig(cs->dpy, cs->configs[i]);
    }
    cs->num_configs = 0;
    cs->last_profile = (VAProfile)-1;
    cs->last_entrypoint = (VAEntrypoint)-1;
}

static int find_qemu_memfd(pid_t pid, const char *needle, uint64_t exact_size, uint64_t *out_size) {
    char dpath[128];
    snprintf(dpath, sizeof(dpath), "/proc/%d/fd", (int)pid);
    DIR *dir = opendir(dpath);
    if (!dir) {
        perror("opendir /proc/<pid>/fd");
        return -1;
    }
    int best_fd = -1;
    uint64_t best_size = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char lpath[512], target[512];
        snprintf(lpath, sizeof(lpath), "%s/%s", dpath, de->d_name);
        ssize_t n = readlink(lpath, target, sizeof(target) - 1);
        if (n <= 0) continue;
        target[n] = '\0';
        if (strncmp(target, "/memfd:", 7) != 0) continue;
        if (needle && !strstr(target, needle)) continue;
        int fd = open(lpath, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) != 0) { close(fd); continue; }
        uint64_t sz = (uint64_t)st.st_size;
        if (exact_size > 0 && sz != exact_size) { close(fd); continue; }
        if (sz > best_size) {
            if (best_fd >= 0) close(best_fd);
            best_fd = fd;
            best_size = sz;
            fprintf(stderr, "aurora-media-host: selected memfd %s (%llu MiB) via %s\n",
                    target, (unsigned long long)(best_size / (1024 * 1024)), lpath);
        } else {
            close(fd);
        }
    }
    closedir(dir);
    if (best_fd >= 0) *out_size = best_size;
    return best_fd;
}

static void handle_client(struct client_state *cs, int cfd) {
    struct avm_hdr h;
    uint8_t *buf = NULL;
    size_t buf_cap = 0;

    fprintf(stderr, "aurora-media-host: client connected\n");
    for (;;) {
        ssize_t r = read_all(cfd, &h, sizeof(h));
        if (r <= 0) break;
        if (h.magic != AVM_MAGIC) {
            fprintf(stderr, "aurora-media-host: bad magic 0x%x\n", h.magic);
            break;
        }
        if (h.payload > 16u * 1024u * 1024u) {
            fprintf(stderr, "aurora-media-host: payload too large %u\n", h.payload);
            break;
        }
        if (h.payload > buf_cap) {
            uint8_t *nb = realloc(buf, h.payload);
            if (!nb) break;
            buf = nb;
            buf_cap = h.payload;
        }
        if (h.payload > 0 && read_all(cfd, buf, h.payload) <= 0)
            break;

        switch (h.cmd) {
        case AVM_CMD_INIT: {
            struct avm_init_rsp rsp;
            memset(&rsp, 0, sizeof(rsp));
            rsp.shm_size = cs->shm_size;
            rsp.page_size = AVM_PAGE_SIZE;
            rsp.max_profiles = (uint32_t)cs->max_profiles;
            rsp.max_entrypoints = (uint32_t)cs->max_entrypoints;
            rsp.max_attribs = (uint32_t)cs->max_attribs;
            rsp.max_image_formats = (uint32_t)cs->max_image_formats;
            rsp.max_subpic_formats = (uint32_t)cs->max_subpic_formats;
            rsp.max_display_attribs = (uint32_t)cs->max_display_attribs;
            rsp.slice_arena_off = AVM_SLICE_ARENA_OFF;
            rsp.slice_arena_size = AVM_SLICE_ARENA_SIZE;
            rsp.surf_arena_off = AVM_SURF_ARENA_OFF;
            const char *v = vaQueryVendorString(cs->dpy);
            snprintf(rsp.vendor, sizeof(rsp.vendor), "aurora-vm-media (0-copy udmabuf) -> %s", v ? v : "v4l2_request");
            send_reply(cfd, h.cmd, VA_STATUS_SUCCESS, &rsp, sizeof(rsp));
            break;
        }
        case AVM_CMD_QUERY_PROFILES: {
            VAProfile profs[64];
            int n = 0;
            VAStatus st = vaQueryConfigProfiles(cs->dpy, profs, &n);
            /* Filter to decode profiles we expose via V4L2/AVD */
            int32_t out[64];
            int m = 0;
            if (st == VA_STATUS_SUCCESS) {
                for (int i = 0; i < n && m < 64; i++) {
                    if (profile_to_v4l2(profs[i]))
                        out[m++] = (int32_t)profs[i];
                }
            }
            send_reply(cfd, h.cmd, st, out, (uint32_t)(m * sizeof(int32_t)));
            break;
        }
        case AVM_CMD_QUERY_ENTRYPOINTS: {
            if (h.payload < sizeof(struct avm_query_ep_req)) {
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                break;
            }
            struct avm_query_ep_req *req = (void *)buf;
            VAEntrypoint eps[16];
            int n = 0;
            VAStatus st = vaQueryConfigEntrypoints(cs->dpy, (VAProfile)req->profile, eps, &n);
            int32_t out[16];
            int m = 0;
            if (st == VA_STATUS_SUCCESS) {
                for (int i = 0; i < n && m < 16; i++) {
                    if (eps[i] == VAEntrypointVLD ||
                        eps[i] == VAEntrypointEncSlice ||
                        eps[i] == VAEntrypointVideoProc)
                        out[m++] = (int32_t)eps[i];
                }
            }
            send_reply(cfd, h.cmd, st, out, (uint32_t)(m * sizeof(int32_t)));
            break;
        }
        case AVM_CMD_GET_CONFIG_ATTRS: {
            struct avm_get_cfg_attrs_req *req = (void *)buf;
            if (h.payload < sizeof(*req) || req->num_attribs < 0 || req->num_attribs > 32) {
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                break;
            }
            VAConfigAttrib attrs[32];
            struct avm_attr *in = (void *)(buf + sizeof(*req));
            for (int i = 0; i < req->num_attribs; i++) {
                attrs[i].type = (VAConfigAttribType)in[i].type;
                attrs[i].value = in[i].value;
            }
            VAStatus st = vaGetConfigAttributes(cs->dpy, (VAProfile)req->profile,
                                                (VAEntrypoint)req->entrypoint,
                                                attrs, req->num_attribs);
            struct avm_attr out[32];
            for (int i = 0; i < req->num_attribs; i++) {
                out[i].type = (uint32_t)attrs[i].type;
                out[i].value = attrs[i].value;
            }
            send_reply(cfd, h.cmd, st, out, (uint32_t)(req->num_attribs * sizeof(struct avm_attr)));
            break;
        }
        case AVM_CMD_CREATE_CONFIG: {
            struct avm_create_cfg_req *req = (void *)buf;
            if (h.payload < sizeof(*req) || req->num_attribs < 0 || req->num_attribs > 32) {
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                break;
            }
            VAConfigAttrib attrs[32];
            struct avm_attr *in = (void *)(buf + sizeof(*req));
            for (int i = 0; i < req->num_attribs; i++) {
                attrs[i].type = (VAConfigAttribType)in[i].type;
                attrs[i].value = in[i].value;
            }
            VAConfigID cid = VA_INVALID_ID;
            VAStatus st = vaCreateConfig(cs->dpy, (VAProfile)req->profile,
                                         (VAEntrypoint)req->entrypoint,
                                         attrs, req->num_attribs, &cid);
            if (st == VA_STATUS_SUCCESS) {
                cs->last_profile = (VAProfile)req->profile;
                cs->last_entrypoint = (VAEntrypoint)req->entrypoint;
                if (cs->num_configs < 32) {
                    cs->configs[cs->num_configs] = cid;
                    cs->cfg_profiles[cs->num_configs] = (VAProfile)req->profile;
                    cs->cfg_entrypoints[cs->num_configs] = (VAEntrypoint)req->entrypoint;
                    cs->num_configs++;
                }
            }
            struct avm_create_cfg_rsp rsp = { .config_id = cid };
            send_reply(cfd, h.cmd, st, &rsp, sizeof(rsp));
            break;
        }
        case AVM_CMD_DESTROY_CONFIG: {
            struct avm_id_req *req = (void *)buf;
            VAStatus st = vaDestroyConfig(cs->dpy, req->id);
            for (int i = 0; i < cs->num_configs; i++) {
                if (cs->configs[i] == req->id) {
                    cs->configs[i] = cs->configs[--cs->num_configs];
                    cs->cfg_profiles[i] = cs->cfg_profiles[cs->num_configs];
                    cs->cfg_entrypoints[i] = cs->cfg_entrypoints[cs->num_configs];
                    break;
                }
            }
            send_reply(cfd, h.cmd, st, NULL, 0);
            break;
        }
        case AVM_CMD_CREATE_SURFACES: {
            struct avm_create_surfs_req *req = (void *)buf;
            if (h.payload < sizeof(*req) || req->num_surfaces == 0 || req->num_surfaces > AVM_MAX_SURFACES) {
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                break;
            }
            VAProfile prof = req->config_id ? find_cfg_profile(cs, req->config_id) : cs->last_profile;
            VAEntrypoint ep = cs->last_entrypoint;
            for (int i = 0; i < cs->num_configs; i++) {
                if (cs->configs[i] == req->config_id) { ep = cs->cfg_entrypoints[i]; break; }
            }
            bool for_enc = (ep == VAEntrypointEncSlice) ||
                           ((req->usage_hint & VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER) != 0);
            uint32_t va_fcc = req->fourcc ? req->fourcc :
                              (req->format == VA_RT_FORMAT_YUV420_10 ? VA_FOURCC_P010 : VA_FOURCC_NV12);
            uint32_t drm_fcc = (va_fcc == VA_FOURCC_P010) ? DRM_FORMAT_P010 : DRM_FORMAT_NV12;
            uint32_t sample_bytes = (va_fcc == VA_FOURCC_P010) ? 2u : 1u;

            uint32_t nw = 0, nh = 0, pitch = 0, uv_off = 0, sz = 0;
            if (for_enc) {
                /* Apple AVE linear NV12/P010 DMABUF layout:
                 * 64B aligned pitch, y_offset=0, uv_offset = pitch * exact_visible_height,
                 * size >= pitch * ALIGN(height, 16) * 3 / 2. */
                nw = req->width;
                nh = (uint32_t)avm_align_up(req->height, 16);
                pitch = (uint32_t)avm_align_up(req->width * sample_bytes, 64);
                uv_off = pitch * req->height;
                sz = pitch * nh * 3u / 2u;
            } else {
                if (query_avd_layout(cs->avd_fd, prof, req->width, req->height, &nw, &nh, &pitch, &sz) < 0) {
                    fprintf(stderr, "aurora-media-host: query_avd_layout failed for %ux%u prof=%d\n",
                            req->width, req->height, prof);
                    send_reply(cfd, h.cmd, VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED, NULL, 0);
                    break;
                }
                if (sample_bytes == 2u) {
                    pitch *= 2u;
                    sz *= 2u;
                }
                uv_off = pitch * nh;
            }
            uint64_t slot_sz = avm_align_up(sz, AVM_PAGE_SIZE);
            struct avm_surf_info out[AVM_MAX_SURFACES];
            uint32_t created = 0;
            VAStatus st = VA_STATUS_SUCCESS;

            for (uint32_t i = 0; i < req->num_surfaces; i++) {
                int slot_idx = -1;
                for (uint32_t k = 0; k < AVM_MAX_SURFACES; k++) {
                    if (!cs->slots[k].used) { slot_idx = (int)k; break; }
                }
                if (slot_idx < 0) { st = VA_STATUS_ERROR_MAX_NUM_EXCEEDED; break; }

                uint64_t off = 0;
                if (shm_alloc(cs, slot_sz, &off) < 0) {
                    fprintf(stderr, "aurora-media-host: shm pool full (need %llu)\n", (unsigned long long)slot_sz);
                    st = VA_STATUS_ERROR_ALLOCATION_FAILED;
                    break;
                }

                struct udmabuf_create uc = {
                    .memfd = (uint32_t)cs->memfd,
                    .flags = UDMABUF_FLAGS_CLOEXEC,
                    .offset = off,
                    .size = slot_sz,
                };
                int dmabuf_fd = ioctl(cs->udma_fd, UDMABUF_CREATE, &uc);
                if (dmabuf_fd < 0) {
                    fprintf(stderr, "aurora-media-host: UDMABUF_CREATE(off=0x%llx sz=0x%llx) failed: %s\n",
                            (unsigned long long)off, (unsigned long long)slot_sz, strerror(errno));
                    st = VA_STATUS_ERROR_ALLOCATION_FAILED;
                    break;
                }

                int va_fd = dup(dmabuf_fd);
                if (va_fd < 0) {
                    close(dmabuf_fd);
                    st = VA_STATUS_ERROR_ALLOCATION_FAILED;
                    break;
                }

                VADRMPRIMESurfaceDescriptor desc;
                memset(&desc, 0, sizeof(desc));
                desc.fourcc = va_fcc;
                desc.width = nw;
                desc.height = req->height;
                desc.num_objects = 1;
                desc.objects[0].fd = va_fd;
                desc.objects[0].size = (uint32_t)slot_sz;
                desc.objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
                desc.num_layers = 1;
                desc.layers[0].drm_format = drm_fcc;
                desc.layers[0].num_planes = 2;
                desc.layers[0].object_index[0] = 0;
                desc.layers[0].offset[0] = 0;
                desc.layers[0].pitch[0] = pitch;
                desc.layers[0].object_index[1] = 0;
                desc.layers[0].offset[1] = uv_off;
                desc.layers[0].pitch[1] = pitch;

                VASurfaceAttrib sa[3];
                memset(sa, 0, sizeof(sa));
                sa[0].type = VASurfaceAttribPixelFormat;
                sa[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
                sa[0].value.type = VAGenericValueTypeInteger;
                sa[0].value.value.i = (int)va_fcc;
                sa[1].type = VASurfaceAttribMemoryType;
                sa[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
                sa[1].value.type = VAGenericValueTypeInteger;
                sa[1].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
                sa[2].type = VASurfaceAttribExternalBufferDescriptor;
                sa[2].flags = VA_SURFACE_ATTRIB_SETTABLE;
                sa[2].value.type = VAGenericValueTypePointer;
                sa[2].value.value.p = &desc;

                VASurfaceID sid = VA_INVALID_SURFACE;
                unsigned int rt_fmt = (va_fcc == VA_FOURCC_P010) ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
                st = vaCreateSurfaces(cs->dpy, rt_fmt,
                                      (unsigned int)nw, (unsigned int)req->height,
                                      &sid, 1, sa, 3);
                if (st != VA_STATUS_SUCCESS) {
                    fprintf(stderr, "aurora-media-host: vaCreateSurfaces(PRIME_2) failed: 0x%x (%s)\n",
                            st, vaErrorStr(st));
                    close(va_fd);
                    close(dmabuf_fd);
                    break;
                }

                struct shm_slot *sl = &cs->slots[slot_idx];
                sl->used = true;
                sl->offset = off;
                sl->size = slot_sz;
                sl->dmabuf_fd = dmabuf_fd;
                sl->va_id = sid;
                sl->width = nw;
                sl->height = for_enc ? req->height : nh;
                sl->pitch = pitch;
                sl->uv_offset = uv_off;
                sl->is_encode = for_enc;
                sl->synced_for_cpu = false;

                out[created].va_id = sid;
                out[created].width = nw;
                out[created].height = for_enc ? req->height : nh;
                out[created].pitch = pitch;
                out[created].uv_offset = uv_off;
                out[created].fourcc = va_fcc;
                out[created].shm_offset = off;
                out[created].shm_size = slot_sz;
                created++;
            }

            if (st != VA_STATUS_SUCCESS) {
                for (uint32_t i = 0; i < created; i++) {
                    struct shm_slot *sl = find_slot_by_va(cs, out[i].va_id);
                    if (sl) free_slot(cs, sl);
                }
                send_reply(cfd, h.cmd, st, NULL, 0);
            } else {
                fprintf(stderr, "aurora-media-host: created %u zero-copy udmabuf %s surfaces (%ux%u pitch=%u uv_off=%u slot=%llu KiB prof=%d)\n",
                        created, for_enc ? "ENC" : "DEC", nw, for_enc ? req->height : nh,
                        pitch, uv_off, (unsigned long long)(slot_sz / 1024), prof);
                send_reply(cfd, h.cmd, VA_STATUS_SUCCESS, out, (uint32_t)(created * sizeof(struct avm_surf_info)));
            }
            break;
        }
        case AVM_CMD_DESTROY_SURFACES: {
            struct avm_destroy_surfs_req *req = (void *)buf;
            uint32_t *ids = (void *)(buf + sizeof(*req));
            if (h.payload < sizeof(*req) + req->num_surfaces * sizeof(uint32_t)) {
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                break;
            }
            for (uint32_t i = 0; i < req->num_surfaces; i++) {
                struct shm_slot *sl = find_slot_by_va(cs, ids[i]);
                if (sl) free_slot(cs, sl);
            }
            send_reply(cfd, h.cmd, VA_STATUS_SUCCESS, NULL, 0);
            break;
        }
        case AVM_CMD_CREATE_CONTEXT: {
            struct avm_create_ctx_req *req = (void *)buf;
            if (h.payload < sizeof(*req) + req->num_render_targets * sizeof(uint32_t)) {
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                break;
            }
            VASurfaceID *rts = (VASurfaceID *)(buf + sizeof(*req));
            VAContextID ctx_id = VA_INVALID_ID;
            VAStatus st = vaCreateContext(cs->dpy, req->config_id, req->width, req->height,
                                          req->flag, rts, (int)req->num_render_targets, &ctx_id);
            if (st == VA_STATUS_SUCCESS && cs->num_contexts < 32)
                cs->contexts[cs->num_contexts++] = ctx_id;
            struct avm_create_ctx_rsp rsp = { .context_id = ctx_id };
            send_reply(cfd, h.cmd, st, &rsp, sizeof(rsp));
            break;
        }
        case AVM_CMD_DESTROY_CONTEXT: {
            struct avm_id_req *req = (void *)buf;
            VAStatus st = vaDestroyContext(cs->dpy, req->id);
            for (int i = 0; i < cs->num_contexts; i++) {
                if (cs->contexts[i] == req->id) {
                    cs->contexts[i] = cs->contexts[--cs->num_contexts];
                    break;
                }
            }
            send_reply(cfd, h.cmd, st, NULL, 0);
            break;
        }
        case AVM_CMD_CREATE_BUFFER: {
            struct avm_create_buf_req *req = (void *)buf;
            if (h.payload < sizeof(*req)) {
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                break;
            }
            size_t total = (size_t)req->size * (size_t)req->num_elements;
            void *data = NULL;
            if (req->in_shm) {
                if (req->shm_offset + total > AVM_SLICE_ARENA_SIZE ||
                    req->shm_offset + total > cs->shm_size) {
                    send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                    break;
                }
                data = cs->shm + req->shm_offset;
            } else if (req->type == VAEncCodedBufferType && h.payload == sizeof(*req)) {
                /* Coded output buffers are allocated empty (data == NULL) by libva */
                data = NULL;
            } else {
                if (h.payload < sizeof(*req) + total) {
                    send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                    break;
                }
                data = total > 0 ? (buf + sizeof(*req)) : NULL;
            }
            /* Sanitize guest pointers inside VAProcPipelineParameterBufferType */
            VAProcPipelineParameterBuffer vpp_copy;
            VARectangle vpp_src_rect, vpp_dst_rect;
            if (req->type == VAProcPipelineParameterBufferType && data && total >= sizeof(vpp_copy)) {
                memcpy(&vpp_copy, data, sizeof(vpp_copy));
                size_t extra = sizeof(vpp_copy);
                uint32_t flags_mask = 0;
                if (!req->in_shm && h.payload >= sizeof(*req) + extra + sizeof(uint32_t)) {
                    memcpy(&flags_mask, (uint8_t *)data + extra, sizeof(uint32_t));
                    extra += sizeof(uint32_t);
                    if ((flags_mask & 1u) && h.payload >= sizeof(*req) + extra + sizeof(VARectangle)) {
                        memcpy(&vpp_src_rect, (uint8_t *)data + extra, sizeof(VARectangle));
                        extra += sizeof(VARectangle);
                        vpp_copy.surface_region = &vpp_src_rect;
                    } else {
                        vpp_copy.surface_region = NULL;
                    }
                    if ((flags_mask & 2u) && h.payload >= sizeof(*req) + extra + sizeof(VARectangle)) {
                        memcpy(&vpp_dst_rect, (uint8_t *)data + extra, sizeof(VARectangle));
                        extra += sizeof(VARectangle);
                        vpp_copy.output_region = &vpp_dst_rect;
                    } else {
                        vpp_copy.output_region = NULL;
                    }
                } else {
                    vpp_copy.surface_region = NULL;
                    vpp_copy.output_region = NULL;
                }
                vpp_copy.filters = NULL;
                vpp_copy.num_filters = 0;
                vpp_copy.forward_references = NULL;
                vpp_copy.num_forward_references = 0;
                vpp_copy.backward_references = NULL;
                vpp_copy.num_backward_references = 0;
                vpp_copy.additional_outputs = NULL;
                vpp_copy.num_additional_outputs = 0;
                vpp_copy.input_color_properties = vpp_copy.input_color_properties;
                vpp_copy.blend_state = NULL;
                vpp_copy.output_hdr_metadata = NULL;
                data = &vpp_copy;
                req->size = sizeof(vpp_copy);
                req->num_elements = 1;
            }
            VABufferID bid = VA_INVALID_ID;
            VAStatus st = vaCreateBuffer(cs->dpy, req->context_id, (VABufferType)req->type,
                                         req->size, req->num_elements, data, &bid);
            struct avm_create_buf_rsp rsp = { .buffer_id = bid };
            send_reply(cfd, h.cmd, st, &rsp, sizeof(rsp));
            break;
        }
        case AVM_CMD_DESTROY_BUFFER: {
            struct avm_id_req *req = (void *)buf;
            VAStatus st = vaDestroyBuffer(cs->dpy, req->id);
            send_reply(cfd, h.cmd, st, NULL, 0);
            break;
        }
        case AVM_CMD_BEGIN_PICTURE: {
            struct avm_begin_pic_req *req = (void *)buf;
            struct shm_slot *sl = find_slot_by_va(cs, req->render_target);
            if (sl && sl->dmabuf_fd >= 0) {
                if (sl->is_encode) {
                    /* Ensure guest-written NV12 bytes are cleaned to DRAM before AVE DMAs them */
                    struct dma_buf_sync s1 = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
                    struct dma_buf_sync s2 = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE };
                    ioctl(sl->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &s1);
                    ioctl(sl->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &s2);
                    sl->synced_for_cpu = false;
                } else if (sl->synced_for_cpu) {
                    struct dma_buf_sync syn = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
                    ioctl(sl->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &syn);
                    sl->synced_for_cpu = false;
                }
            }
            VAStatus st = vaBeginPicture(cs->dpy, req->context_id, req->render_target);
            send_reply(cfd, h.cmd, st, NULL, 0);
            break;
        }
        case AVM_CMD_RENDER_PICTURE: {
            struct avm_render_pic_req *req = (void *)buf;
            if (h.payload < sizeof(*req) + req->num_buffers * sizeof(uint32_t)) {
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_INVALID_PARAMETER, NULL, 0);
                break;
            }
            VABufferID *bids = (VABufferID *)(buf + sizeof(*req));
            VAStatus st = vaRenderPicture(cs->dpy, req->context_id, bids, (int)req->num_buffers);
            send_reply(cfd, h.cmd, st, NULL, 0);
            break;
        }
        case AVM_CMD_END_PICTURE: {
            struct avm_end_pic_req *req = (void *)buf;
            VAStatus st = vaEndPicture(cs->dpy, req->context_id);
            if (st != VA_STATUS_SUCCESS) {
                fprintf(stderr, "aurora-media-host: vaEndPicture(ctx=0x%x) -> 0x%x (%s)\n",
                        req->context_id, st, vaErrorStr(st));
            }
            send_reply(cfd, h.cmd, st, NULL, 0);
            break;
        }
        case AVM_CMD_SYNC_SURFACE: {
            struct avm_id_req *req = (void *)buf;
            VAStatus st = vaSyncSurface(cs->dpy, req->id);
            if (st == VA_STATUS_SUCCESS) {
                struct shm_slot *sl = find_slot_by_va(cs, req->id);
                if (sl && sl->dmabuf_fd >= 0) {
                    struct dma_buf_sync syn = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
                    ioctl(sl->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &syn);
                    sl->synced_for_cpu = true;
                }
            }
            send_reply(cfd, h.cmd, st, NULL, 0);
            break;
        }
        case AVM_CMD_QUERY_SURFACE_STATUS: {
            struct avm_id_req *req = (void *)buf;
            VASurfaceStatus ss = VASurfaceReady;
            VAStatus st = vaQuerySurfaceStatus(cs->dpy, req->id, &ss);
            struct avm_surf_status_rsp rsp = { .surf_status = (uint32_t)ss };
            send_reply(cfd, h.cmd, st, &rsp, sizeof(rsp));
            break;
        }
        case AVM_CMD_READ_CODED_BUF: {
            struct avm_id_req *req = (void *)buf;
            VACodedBufferSegment *seg = NULL;
            VAStatus st = vaMapBuffer(cs->dpy, req->id, (void **)&seg);
            if (st != VA_STATUS_SUCCESS || !seg) {
                send_reply(cfd, h.cmd, st != VA_STATUS_SUCCESS ? st : VA_STATUS_ERROR_OPERATION_FAILED, NULL, 0);
                break;
            }
            size_t total = 0;
            for (VACodedBufferSegment *s = seg; s; s = s->next)
                total += s->size;
            uint32_t rlen = (uint32_t)(sizeof(struct avm_coded_buf_rsp) + total);
            uint8_t *rbuf = malloc(rlen);
            if (!rbuf) {
                vaUnmapBuffer(cs->dpy, req->id);
                send_reply(cfd, h.cmd, VA_STATUS_ERROR_ALLOCATION_FAILED, NULL, 0);
                break;
            }
            struct avm_coded_buf_rsp *rsp = (void *)rbuf;
            rsp->size = (uint32_t)total;
            rsp->bit_offset = seg->bit_offset;
            rsp->status = seg->status;
            rsp->_pad = 0;
            size_t pos = sizeof(*rsp);
            for (VACodedBufferSegment *s = seg; s; s = s->next) {
                if (s->size > 0 && s->buf) {
                    memcpy(rbuf + pos, s->buf, s->size);
                    pos += s->size;
                }
            }
            vaUnmapBuffer(cs->dpy, req->id);
            send_reply(cfd, h.cmd, VA_STATUS_SUCCESS, rbuf, rlen);
            free(rbuf);
            break;
        }
        case AVM_CMD_TERMINATE: {
            client_cleanup(cs);
            send_reply(cfd, h.cmd, VA_STATUS_SUCCESS, NULL, 0);
            goto done;
        }
        default:
            send_reply(cfd, h.cmd, VA_STATUS_ERROR_UNIMPLEMENTED, NULL, 0);
            break;
        }
    }
done:
    client_cleanup(cs);
    free(buf);
    fprintf(stderr, "aurora-media-host: client disconnected\n");
}

int main(int argc, char **argv) {
    pid_t qemu_pid = 0;
    const char *needle = "memory-backend-memfd";
    uint64_t exact_size = 0;
    uint32_t port = AVM_VSOCK_PORT;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--qemu-pid") && i + 1 < argc)
            qemu_pid = (pid_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--memfd-name") && i + 1 < argc)
            needle = argv[++i];
        else if (!strcmp(argv[i], "--memfd-mb") && i + 1 < argc)
            exact_size = (uint64_t)strtoull(argv[++i], NULL, 10) * 1024ull * 1024ull;
        else if (!strcmp(argv[i], "--port") && i + 1 < argc)
            port = (uint32_t)atoi(argv[++i]);
    }
    if (qemu_pid <= 0) {
        fprintf(stderr, "Usage: %s --qemu-pid <pid> [--memfd-name aurora_mem] [--port 5100]\n", argv[0]);
        return 1;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    struct client_state cs;
    memset(&cs, 0, sizeof(cs));
    cs.last_profile = (VAProfile)-1;
    cs.last_entrypoint = (VAEntrypoint)-1;
    for (uint32_t i = 0; i < AVM_MAX_SURFACES; i++) {
        cs.slots[i].dmabuf_fd = -1;
        cs.slots[i].va_id = VA_INVALID_SURFACE;
    }

    cs.memfd = find_qemu_memfd(qemu_pid, needle, exact_size, &cs.shm_size);
    if (cs.memfd < 0) {
        fprintf(stderr, "aurora-media-host: failed to find memfd '%s' in pid %d\n", needle, qemu_pid);
        return 1;
    }
    cs.shm = mmap(NULL, cs.shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, cs.memfd, 0);
    if (cs.shm == MAP_FAILED) {
        perror("mmap memfd");
        return 1;
    }

    cs.udma_fd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (cs.udma_fd < 0) {
        perror("open /dev/udmabuf");
        return 1;
    }
    cs.avd_fd = open("/dev/video12", O_RDWR | O_CLOEXEC);
    if (cs.avd_fd < 0) {
        perror("open /dev/video12");
        return 1;
    }
    cs.drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (cs.drm_fd < 0) {
        perror("open /dev/dri/renderD128");
        return 1;
    }

    cs.dpy = vaGetDisplayDRM(cs.drm_fd);
    if (!cs.dpy) {
        fprintf(stderr, "aurora-media-host: vaGetDisplayDRM failed\n");
        return 1;
    }
    int maj = 0, min = 0;
    VAStatus st = vaInitialize(cs.dpy, &maj, &min);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "aurora-media-host: vaInitialize failed: %s\n", vaErrorStr(st));
        return 1;
    }
    cs.max_profiles = vaMaxNumProfiles(cs.dpy);
    cs.max_entrypoints = vaMaxNumEntrypoints(cs.dpy);
    cs.max_attribs = vaMaxNumConfigAttributes(cs.dpy);
    cs.max_image_formats = vaMaxNumImageFormats(cs.dpy);
    cs.max_subpic_formats = vaMaxNumSubpictureFormats(cs.dpy);
    cs.max_display_attribs = vaMaxNumDisplayAttributes(cs.dpy);
    fprintf(stderr, "aurora-media-host: VA-API %d.%d ready (%s), shm=%llu MiB\n",
            maj, min, vaQueryVendorString(cs.dpy),
            (unsigned long long)(cs.shm_size / (1024 * 1024)));

    int sfd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (sfd < 0) {
        perror("socket AF_VSOCK");
        return 1;
    }
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = VMADDR_CID_ANY;
    addr.svm_port = port;
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind vsock");
        return 1;
    }
    if (listen(sfd, 4) < 0) {
        perror("listen vsock");
        return 1;
    }
    fprintf(stderr, "aurora-media-host: listening on vsock port %u\n", port);

    while (!g_stop) {
        struct sockaddr_vm peer;
        socklen_t plen = sizeof(peer);
        int cfd = accept(sfd, (struct sockaddr *)&peer, &plen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        handle_client(&cs, cfd);
        close(cfd);
    }

    vaTerminate(cs.dpy);
    close(sfd);
    close(cs.drm_fd);
    close(cs.avd_fd);
    close(cs.udma_fd);
    munmap(cs.shm, cs.shm_size);
    close(cs.memfd);
    return 0;
}
