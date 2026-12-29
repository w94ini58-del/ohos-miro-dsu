/*
 * env_probe — 一次性验证 miro 内核能不能满足鸿蒙用户态的硬依赖
 *
 * 对应预检结论里的几条：/dev/binder、/dev/ashmem、/dev/dri、/dev/input、/dev/fuse、dmabuf heap。
 * 不依赖第三方库，静态链接，可 push 到 DSU 的 system 里直接跑。
 *
 * 用法:
 *   env_probe                 # 全量探测
 *   env_probe --quiet         # 只打印 FAIL
 * 输出: PASS/INFO/FAIL 行 + 末行 RESULT <失败数>
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <drm/drm.h>
#include <linux/android/binder.h>
#include <linux/input.h>

#ifndef BINDER_VERSION
#define BINDER_VERSION _IOWR('b', 9, struct binder_version)
#endif
#ifndef ASHMEM_SET_SIZE
#define ASHMEM_SET_SIZE _IOW('a', 3, size_t)
#endif

static int g_fails = 0;
static int g_quiet = 0;

static void ok(const char *what, const char *detail) {
    if (!g_quiet) printf("PASS %-34s %s\n", what, detail ? detail : "");
}
static void note(const char *what, const char *detail) {
    if (!g_quiet) printf("INFO %-34s %s\n", what, detail ? detail : "");
}
static void bad(const char *what, const char *detail) {
    g_fails++;
    printf("FAIL %-34s %s\n", what, detail ? detail : "");
}
static int has_dev(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

/* ---------- binder ---------- */
static void probe_binder(void) {
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        char b[128];
        snprintf(b, sizeof(b), "open 失败 errno=%d(%s)", errno, strerror(errno));
        bad("/dev/binder", b);
        return;
    }
    struct binder_version ver;
    memset(&ver, 0, sizeof(ver));
    if (ioctl(fd, BINDER_VERSION, &ver) < 0) {
        char b[128];
        snprintf(b, sizeof(b), "BINDER_VERSION 失败 errno=%d(%s)", errno, strerror(errno));
        bad("/dev/binder", b);
    } else {
        char b[64];
        snprintf(b, sizeof(b), "protocol_version=%d", ver.protocol_version);
        ok("/dev/binder", b);
    }
    close(fd);
}

/* ---------- ashmem ---------- */
static void probe_ashmem(void) {
    int fd = open("/dev/ashmem", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        char b[128];
        snprintf(b, sizeof(b), "open 失败 errno=%d(%s)", errno, strerror(errno));
        bad("/dev/ashmem", b);
        return;
    }
    size_t sz = 4096;
    if (ioctl(fd, ASHMEM_SET_SIZE, sz) < 0) {
        char b[128];
        snprintf(b, sizeof(b), "SET_SIZE 失败 errno=%d(%s)", errno, strerror(errno));
        bad("/dev/ashmem", b);
    } else {
        ok("/dev/ashmem", "SET_SIZE 4096 成功");
    }
    close(fd);
}

/* ---------- drm ---------- */
static void probe_drm(void) {
    const char *cands[] = {"/dev/dri/card0", "/dev/dri/renderD128", NULL};
    int found = 0;
    for (int i = 0; cands[i]; i++) {
        int fd = open(cands[i], O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        found++;
        struct drm_version v;
        memset(&v, 0, sizeof(v));
        char name[64] = {0}, date[64] = {0}, desc[128] = {0};
        v.name = name; v.name_len = sizeof(name) - 1;
        v.date = date; v.date_len = sizeof(date) - 1;
        v.desc = desc; v.desc_len = sizeof(desc) - 1;
        char b[256];
        if (ioctl(fd, DRM_IOCTL_VERSION, &v) < 0) {
            snprintf(b, sizeof(b), "VERSION 失败 errno=%d", errno);
            bad(cands[i], b);
            close(fd);
            continue;
        }
        snprintf(b, sizeof(b), "%s %d.%d.%d", name, v.version_major, v.version_minor,
                 v.version_patchlevel);
        ok(cands[i], b);

        struct drm_mode_card_res res;
        memset(&res, 0, sizeof(res));
        if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0) {
            snprintf(b, sizeof(b), "crtc=%u conn=%u enc=%u max %ux%u", res.count_crtcs,
                     res.count_connectors, res.count_encoders, res.max_width, res.max_height);
            note("  modeset 能力", b);
        } else {
            snprintf(b, sizeof(b), "GETRESOURCES 失败 errno=%d（仅渲染节点?）", errno);
            note("  modeset 能力", b);
        }
        close(fd);
    }
    if (!found) bad("/dev/dri/*", "一个都打不开");
}

/* ---------- evdev ---------- */
static void probe_input(void) {
    DIR *d = opendir("/dev/input");
    if (!d) {
        bad("/dev/input", "目录不存在或不可读");
        return;
    }
    struct dirent *e;
    int n = 0, touch = 0;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "event", 5)) continue;
        char p[320];
        snprintf(p, sizeof(p), "/dev/input/%s", e->d_name);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        n++;
        char name[128] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        uint8_t absbits[(ABS_MAX + 8) / 8] = {0};
        int is_touch = 0;
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
            if (absbits[ABS_MT_POSITION_X / 8] & (1u << (ABS_MT_POSITION_X % 8))) is_touch = 1;
            if (absbits[ABS_X / 8] & (1u << (ABS_X % 8))) is_touch = 1;
        }
        char b[300];
        if (is_touch) {
            touch++;
            struct input_absinfo ai;
            if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ai) == 0)
                snprintf(b, sizeof(b), "%s [%s] X %d..%d", e->d_name, name, ai.minimum,
                         ai.maximum);
            else
                snprintf(b, sizeof(b), "%s [%s]", e->d_name, name);
            ok("触摸设备", b);
        } else {
            snprintf(b, sizeof(b), "%s [%s]", e->d_name, name);
            note("输入设备", b);
        }
        close(fd);
    }
    closedir(d);
    char b[64];
    snprintf(b, sizeof(b), "%d 个 event 节点，%d 个触摸", n, touch);
    if (n == 0) bad("/dev/input/event*", "没有节点");
    else note("/dev/input 概况", b);
}

/* ---------- 其它节点 ---------- */
static void probe_misc(void) {
    static const struct {
        const char *p;
        const char *why;
    } items[] = {
        {"/dev/fuse", "fuse（OH 文件系统）"},
        {"/dev/dma_heap/system", "dmabuf heaps（OH 图形缓冲）"},
        {"/dev/__parameters__", "OH param（应由 OH init 自建）"},
        {"/dev/kmsg", "内核日志"},
    };
    for (unsigned i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        char b[200];
        snprintf(b, sizeof(b), "%s  %s", has_dev(items[i].p) ? "存在" : "不存在", items[i].why);
        note(items[i].p, b);
    }
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--quiet")) g_quiet = 1;

    char b[128];
    snprintf(b, sizeof(b), "uid=%d euid=%d（modeset/挂载需要 root）", getuid(), geteuid());
    note("身份", b);

    probe_binder();
    probe_ashmem();
    probe_drm();
    probe_input();
    probe_misc();

    printf("RESULT %d\n", g_fails);
    return g_fails ? 1 : 0;
}
