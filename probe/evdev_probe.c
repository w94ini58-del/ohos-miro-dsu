/*
 * evdev_probe — 枚举 Android/Linux 上的 /dev/input/event*，判断触摸节点与能力范围
 *
 * 用途：鸿蒙用户态没有 evdev 消费者（镜像内 0 处 /dev/input 引用），触摸只能由我们
 *       自己写的服务直读 evdev。这个工具先回答两个问题：
 *         1) 哪个 event 节点是触摸屏（有 ABS_MT_POSITION_X/Y）
 *         2) 它的坐标范围、压力/槽位能力是多少（写驱动映射时要用）
 *
 * 用法：
 *   evdev_probe                 # 枚举并给出结论
 *   evdev_probe --dump 3        # 额外读 3 秒原始事件，验证真的有事件上来
 *   evdev_probe --quiet         # 只打印 FAIL/结论
 *
 * 退出码：0 = 找到触摸节点；1 = 没找到；2 = 打不开 /dev/input
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int g_quiet;

#define P(fmt, ...) do { if (!g_quiet) printf(fmt "\n", ##__VA_ARGS__); } while (0)
#define FAIL(fmt, ...) do { printf("FAIL " fmt "\n", ##__VA_ARGS__); } while (0)
#define INFO(fmt, ...) do { printf("INFO " fmt "\n", ##__VA_ARGS__); } while (0)

static const char *ev_abs_name(int code) {
    switch (code) {
    case ABS_X: return "ABS_X";
    case ABS_Y: return "ABS_Y";
    case ABS_PRESSURE: return "ABS_PRESSURE";
    case ABS_MT_SLOT: return "ABS_MT_SLOT";
    case ABS_MT_TOUCH_MAJOR: return "ABS_MT_TOUCH_MAJOR";
    case ABS_MT_POSITION_X: return "ABS_MT_POSITION_X";
    case ABS_MT_POSITION_Y: return "ABS_MT_POSITION_Y";
    case ABS_MT_TRACKING_ID: return "ABS_MT_TRACKING_ID";
    case ABS_MT_PRESSURE: return "ABS_MT_PRESSURE";
    default: return NULL;
    }
}

int main(int argc, char **argv) {
    int dump_sec = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump_sec = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quiet")) g_quiet = 1;
        else { fprintf(stderr, "usage: %s [--dump SEC] [--quiet]\n", argv[0]); return 2; }
    }

    int touch_fd = -1, touch_max_x = 0, touch_max_y = 0, n_touch = 0;

    for (int idx = 0; idx < 32; idx++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", idx);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            if (errno == ENOENT) continue;
            FAIL("open %s: %s", path, strerror(errno));
            continue;
        }

        char name[128] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) strcpy(name, "?");

        unsigned long absbits[(ABS_MAX / (8 * sizeof(unsigned long))) + 1];
        memset(absbits, 0, sizeof(absbits));
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);

        int is_touch = 0, maxx = 0, maxy = 0;
        for (int code = 0; code <= ABS_MAX; code++) {
            if (!(absbits[code / (8 * sizeof(unsigned long))] &
                  (1UL << (code % (8 * sizeof(unsigned long)))))) continue;
            struct input_absinfo ai;
            memset(&ai, 0, sizeof(ai));
            if (ioctl(fd, EVIOCGABS(code), &ai) < 0) continue;
            const char *nm = ev_abs_name(code);
            if (!nm) continue;
            P("     %-20s min=%d max=%d", nm, ai.minimum, ai.maximum);
            if (code == ABS_MT_POSITION_X) { is_touch |= 1; maxx = ai.maximum; }
            if (code == ABS_MT_POSITION_Y) { is_touch |= 2; maxy = ai.maximum; }
        }

        if (is_touch == 3) {
            n_touch++;
            INFO("%s  \"%s\"  触摸屏  X:0..%d  Y:0..%d", path, name, maxx, maxy);
            if (touch_fd < 0) { touch_fd = fd; touch_max_x = maxx; touch_max_y = maxy; }
            else close(fd);
        } else {
            INFO("%s  \"%s\"  非触摸（缺 ABS_MT_POSITION_X/Y）", path, name);
            close(fd);
        }
    }

    if (!n_touch) {
        FAIL("没有找到任何多点触摸节点（/dev/input 可能没 bind 进来，或权限不足）");
        return 1;
    }
    INFO("共 %d 个触摸节点", n_touch);

    if (dump_sec > 0 && touch_fd >= 0) {
        struct input_event ev;
        time_t end = time(NULL) + dump_sec;
        int got = 0;
        P("     开始 dump %d 秒……（请划一下屏幕）", dump_sec);
        while (time(NULL) < end) {
            ssize_t n = read(touch_fd, &ev, sizeof(ev));
            if (n != (ssize_t)sizeof(ev)) { usleep(20000); continue; }
            if (ev.type == EV_SYN) continue;
            P("     t=%ld.%06ld type=%d code=%d value=%d", (long)ev.time.tv_sec,
              (long)ev.time.tv_usec, ev.type, ev.code, ev.value);
            got++;
        }
        if (got) INFO("dump 到 %d 个事件，坐标上限 %dx%d", got, touch_max_x, touch_max_y);
        else FAIL("dump 期间没有任何事件 —— 触摸中断没上报");
    }

    printf("RESULT touch_nodes=%d max_x=%d max_y=%d\n", n_touch, touch_max_x, touch_max_y);
    if (touch_fd >= 0) close(touch_fd);
    return 0;
}
