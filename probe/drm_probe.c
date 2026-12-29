/*
 * drm_probe — 在 Android 内核上用 DRM/KMS 直接上屏（不依赖 libdrm）
 *
 * 用途：验证“鸿蒙的显示 HDI 服务能否绕开 HDF，直接对 /dev/dri/card0 提交”。
 * 对应 K40S 那次 drm8 PASS 的同类做法，但目标机是 miro（SM8750 / dpu1）。
 *
 * 只依赖 kernel uapi 头（drm.h / drm_mode.h / drm_fourcc.h），静态链接，
 * 可在 OH（musl）或 Android（bionic）用户态直接运行。
 *
 * SETCRTC 需要 DRM master：必须由 root 启动的进程执行。
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#define MAX_CONN 64
#define MAX_CRTC 32
#define MAX_ENCO 32

static int g_fd = -1;
static volatile sig_atomic_t g_stop = 0;
static int g_verbose = 1;

static void on_sig(int s) { (void)s; g_stop = 1; }

static int fail(const char *what) {
    fprintf(stderr, "FAIL %-42s errno=%d (%s)\n", what, errno, strerror(errno));
    return -1;
}
static void pass(const char *what, const char *detail) {
    if (g_verbose) printf("PASS %-42s %s\n", what, detail ? detail : "");
}
static void info(const char *what, const char *detail) {
    printf("INFO %-42s %s\n", what, detail ? detail : "");
}

static int drm_get_resources(int fd, struct drm_mode_card_res *res) {
    memset(res, 0, sizeof(*res));
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, res) < 0) return -1;
    return 0;
}

/* 取第一块已连接的 connector（带模式） */
static int find_connected(int fd, uint32_t *conn_ids, int n, int *out_idx,
                          struct drm_mode_get_connector *out_conn) {
    for (int i = 0; i < n; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof(c));
        c.connector_id = conn_ids[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) continue;
        if (c.connection != 1 || c.count_modes == 0) continue;

        struct drm_mode_modeinfo *modes = calloc(c.count_modes, sizeof(*modes));
        if (!modes) return -1;
        uint32_t nmodes = c.count_modes;
        memset(&c, 0, sizeof(c));
        c.connector_id = conn_ids[i];
        c.modes_ptr = (uint64_t)(uintptr_t)modes;
        c.count_modes = nmodes;
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) {
            free(modes);
            continue;
        }
        *out_idx = i;
        *out_conn = c;
        out_conn->modes_ptr = (uint64_t)(uintptr_t)modes;
        return 0;
    }
    return -1;
}

static int pick_crtc_for(int fd, uint32_t encoder_id, uint32_t *crtc_bitmap,
                         const uint32_t *crtc_ids, int ncrtc,
                         struct drm_mode_get_encoder *enc) {
    memset(enc, 0, sizeof(*enc));
    enc->encoder_id = encoder_id;
    if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, enc) < 0) return -1;
    if (enc->crtc_id) {
        *crtc_bitmap = 1u << 0;
        return 0;
    }
    for (int i = 0; i < ncrtc && i < 32; i++) {
        if (enc->possible_crtcs & (1u << i)) {
            *crtc_bitmap = 1u << i;
            (void)crtc_ids;
            return 0;
        }
    }
    return -1;
}

static void fill_bars(uint8_t *map, uint32_t w, uint32_t h, uint32_t pitch) {
    /* 八条竖色块：白 黄 青 绿 品 红 蓝 黑（XRGB8888） */
    static const uint32_t colors[8] = {
        0x00FFFFFF, 0x00FFFF00, 0x0000FFFF, 0x0000FF00,
        0x00FF00FF, 0x00FF0000, 0x000000FF, 0x00000000,
    };
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(map + (uint64_t)y * pitch);
        for (uint32_t x = 0; x < w; x++) {
            uint32_t bar = (uint64_t)x * 8 / w;
            if (bar > 7) bar = 7;
            row[x] = colors[bar];
        }
    }
}

int main(int argc, char **argv) {
    int card = 0, list_only = 0, secs = 3;
    int want_w = 0, want_h = 0;
    const char *dump_path = NULL;
    const char *dev = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--card") && i + 1 < argc) card = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dev") && i + 1 < argc) dev = argv[++i];
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
            if (sscanf(argv[++i], "%dx%d", &want_w, &want_h) != 2) want_w = want_h = 0;
        } else if (!strcmp(argv[i], "--time") && i + 1 < argc) secs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump_path = argv[++i];
        else if (!strcmp(argv[i], "--list")) list_only = 1;
        else if (!strcmp(argv[i], "--quiet")) g_verbose = 0;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("usage: drm_probe [--card N] [--dev /dev/dri/cardN] [--list]\n"
                   "                 [--mode WxH] [--time SEC] [--dump PATH]\n");
            return 0;
        }
    }

    char path[64];
    if (dev) snprintf(path, sizeof(path), "%s", dev);
    else snprintf(path, sizeof(path), "/dev/dri/card%d", card);

    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        /* 有些机器只给了 renderD128（不能 SETCRTC，但能查能力） */
        const char *alt = "/dev/dri/renderD128";
        fd = open(alt, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            fail("open /dev/dri/card*");
            return 1;
        }
        info("open", alt);
        list_only = 1;
    } else {
        info("open", path);
    }
    g_fd = fd;

    struct drm_version ver;
    memset(&ver, 0, sizeof(ver));
    if (ioctl(fd, DRM_IOCTL_VERSION, &ver) == 0) {
        char name[64] = {0}, date[64] = {0}, desc[128] = {0};
        ver.name = name; ver.name_len = sizeof(name) - 1;
        ver.date = date; ver.date_len = sizeof(date) - 1;
        ver.desc = desc; ver.desc_len = sizeof(desc) - 1;
        ioctl(fd, DRM_IOCTL_VERSION, &ver);
        char buf[256];
        snprintf(buf, sizeof(buf), "%s %d.%d.%d %s", name, ver.version_major,
                 ver.version_minor, ver.version_patchlevel, date);
        info("drm version", buf);
    } else {
        info("drm version", "(unsupported)");
    }

    struct drm_mode_card_res res;
    if (drm_get_resources(fd, &res) < 0) {
        fail("GETRESOURCES(count)");
        return 1;
    }

    uint32_t crtc_ids[MAX_CRTC] = {0}, conn_ids[MAX_CONN] = {0}, enc_ids[MAX_ENCO] = {0};
    int ncrtc = res.count_crtcs > MAX_CRTC ? MAX_CRTC : (int)res.count_crtcs;
    int nconn = res.count_connectors > MAX_CONN ? MAX_CONN : (int)res.count_connectors;
    int nenc = res.count_encoders > MAX_ENCO ? MAX_ENCO : (int)res.count_encoders;

    memset(&res, 0, sizeof(res));
    res.crtc_id_ptr = (uint64_t)(uintptr_t)crtc_ids;
    res.connector_id_ptr = (uint64_t)(uintptr_t)conn_ids;
    res.encoder_id_ptr = (uint64_t)(uintptr_t)enc_ids;
    res.count_crtcs = ncrtc;
    res.count_connectors = nconn;
    res.count_encoders = nenc;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        fail("GETRESOURCES(list)");
        return 1;
    }

    char buf[256];
    snprintf(buf, sizeof(buf), "crtc=%d conn=%d enc=%d fb=%u  max %ux%u", ncrtc, nconn,
             nenc, res.count_fbs, res.max_width, res.max_height);
    info("resources", buf);

    FILE *dump = dump_path ? fopen(dump_path, "w") : stdout;
    if (!dump) dump = stdout;

    for (int i = 0; i < nconn; i++) {
        struct drm_mode_get_connector c;
        memset(&c, 0, sizeof(c));
        c.connector_id = conn_ids[i];
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) continue;
        uint32_t nmodes = c.count_modes;
        fprintf(dump, "connector id=%u type=%u id#=%u connection=%u modes=%u enc=%u\n",
                c.connector_id, c.connector_type, c.connector_type_id, c.connection,
                nmodes, c.encoder_id);
        if (nmodes) {
            struct drm_mode_modeinfo *m = calloc(nmodes, sizeof(*m));
            if (m) {
                memset(&c, 0, sizeof(c));
                c.connector_id = conn_ids[i];
                c.modes_ptr = (uint64_t)(uintptr_t)m;
                c.count_modes = nmodes;
                if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) == 0) {
                    for (uint32_t k = 0; k < c.count_modes && k < 8; k++)
                        fprintf(dump, "  mode %ux%u@%u clock=%u flags=0x%x\n",
                                m[k].hdisplay, m[k].vdisplay, m[k].vrefresh, m[k].clock,
                                m[k].flags);
                    if (c.count_modes > 8)
                        fprintf(dump, "  ... %u more\n", c.count_modes - 8);
                }
                free(m);
            }
        }
    }
    if (dump != stdout) fclose(dump);

    int cidx = -1;
    struct drm_mode_get_connector conn;
    memset(&conn, 0, sizeof(conn));
    if (find_connected(fd, conn_ids, nconn, &cidx, &conn) < 0) {
        info("connected", "无已连接显示器（headless 或面板未绑）");
        close(fd);
        printf("RESULT 0\n");
        return 0;
    }
    struct drm_mode_modeinfo *mode =
        (struct drm_mode_modeinfo *)(uintptr_t)conn.modes_ptr;
    snprintf(buf, sizeof(buf), "id=%u %ux%u@%u enc=%u", conn.connector_id, mode->hdisplay,
             mode->vdisplay, mode->vrefresh, conn.encoder_id);
    pass("connected connector", buf);

    if (list_only) {
        free(mode);
        close(fd);
        printf("RESULT 0\n");
        return 0;
    }

    uint32_t bitmap = 0;
    struct drm_mode_get_encoder enc;
    if (pick_crtc_for(fd, conn.encoder_id, &bitmap, crtc_ids, ncrtc, &enc) < 0) {
        free(mode);
        close(fd);
        fail("GETENCODER/pick crtc");
        printf("RESULT 1\n");
        return 1;
    }
    int crtc_idx = 0;
    while (crtc_idx < 32 && !(bitmap & (1u << crtc_idx))) crtc_idx++;
    uint32_t crtc_id = enc.crtc_id ? enc.crtc_id : crtc_ids[crtc_idx];

    /* 保存当前 CRTC 状态，退出时尽量还原 */
    struct drm_mode_crtc saved;
    memset(&saved, 0, sizeof(saved));
    saved.crtc_id = crtc_id;
    int have_saved = ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &saved) == 0;
    snprintf(buf, sizeof(buf), "crtc_id=%u (saved mode_valid=%d %ux%u)", crtc_id,
             have_saved ? saved.mode_valid : 0, have_saved ? saved.mode.hdisplay : 0,
             have_saved ? saved.mode.vdisplay : 0);
    pass("pick crtc", buf);

    uint32_t w = want_w ? (uint32_t)want_w : mode->hdisplay;
    uint32_t h = want_h ? (uint32_t)want_h : mode->vdisplay;
    struct drm_mode_modeinfo use = *mode;
    if (want_w && want_h) {
        use.hdisplay = (uint16_t)w;
        use.vdisplay = (uint16_t)h;
    }

    struct drm_mode_create_dumb cd;
    memset(&cd, 0, sizeof(cd));
    cd.width = w; cd.height = h; cd.bpp = 32;
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0) {
        free(mode);
        close(fd);
        fail("CREATE_DUMB");
        printf("RESULT 2\n");
        return 2;
    }
    snprintf(buf, sizeof(buf), "handle=%u pitch=%u size=%llu (%ux%u)", cd.handle, cd.pitch,
             (unsigned long long)cd.size, w, h);
    pass("dumb buffer", buf);

    struct drm_mode_fb_cmd2 fb;
    memset(&fb, 0, sizeof(fb));
    fb.width = w; fb.height = h;
    fb.pixel_format = DRM_FORMAT_XRGB8888;
    fb.handles[0] = cd.handle;
    fb.pitches[0] = cd.pitch;
    fb.modifier[0] = DRM_FORMAT_MOD_LINEAR;
    if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) {
        free(mode);
        close(fd);
        fail("ADDFB2");
        printf("RESULT 3\n");
        return 3;
    }
    snprintf(buf, sizeof(buf), "fb_id=%u", fb.fb_id);
    pass("addfb2", buf);

    struct drm_mode_map_dumb md;
    memset(&md, 0, sizeof(md));
    md.handle = cd.handle;
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md) < 0) {
        free(mode);
        close(fd);
        fail("MAP_DUMB");
        printf("RESULT 4\n");
        return 4;
    }
    uint8_t *map = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
    if (map == MAP_FAILED) {
        free(mode);
        close(fd);
        fail("mmap dumb");
        printf("RESULT 5\n");
        return 5;
    }
    fill_bars(map, w, h, cd.pitch);
    pass("fill color bars", "XRGB8888");

    struct drm_mode_crtc set;
    memset(&set, 0, sizeof(set));
    set.crtc_id = crtc_id;
    set.fb_id = fb.fb_id;
    set.set_connectors_ptr = (uint64_t)(uintptr_t)&conn.connector_id;
    set.count_connectors = 1;
    set.mode = use;
    set.mode_valid = 1;
    if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set) < 0) {
        /* 再试一次：用 connector 原始模式（防止 --mode 覆盖出错） */
        set.mode = *mode;
        if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set) < 0) {
            munmap(map, cd.size);
            free(mode);
            close(fd);
            fail("SETCRTC");
            printf("RESULT 6\n");
            return 6;
        }
    }
    snprintf(buf, sizeof(buf), "%ux%u crtc=%u fb=%u", use.hdisplay, use.vdisplay, crtc_id,
             fb.fb_id);
    pass("SETCRTC", buf);
    printf("INFO %-42s 屏上应出现 8 条竖色块，%d 秒后退出\n", "expect", secs);

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    for (int t = 0; t < secs * 10 && !g_stop; t++) usleep(100000);

    if (have_saved && saved.fb_id) {
        struct drm_mode_crtc back = saved;
        back.set_connectors_ptr = (uint64_t)(uintptr_t)&conn.connector_id;
        back.count_connectors = 1;
        if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &back) == 0) pass("restore crtc", "ok");
        else info("restore crtc", "skip");
    }

    munmap(map, cd.size);
    free(mode);
    close(fd);
    printf("RESULT 0\n");
    return 0;
}
