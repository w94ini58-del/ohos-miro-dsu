/*
 * oh-ns-launch — 在 Android 用户态里给鸿蒙 rootfs 开一个 PID/mount namespace 并启动它的 init
 *
 * 为什么不用 DSU 直接换 /system：
 *   AOSP init 的执行链是 /init(ramdisk) → execv("/system/bin/init","selinux_setup")
 *   → 加载 /system/etc/selinux 策略 → 再 execv 自己 "second_stage"。
 *   也就是说 /system/bin/init 必须是**带阶段参数的 Android init**，把鸿蒙 init 放那儿
 *   只会被当成 selinux_setup 阶段调用，直接走偏。
 *
 * 所以第一阶段先走「宿主不动、鸿蒙进 namespace」：
 *   - 鸿蒙 init 在 PID namespace 里是 PID 1，能正常回收孤儿进程
 *   - /dev /proc /sys 从宿主 bind 进去，/vendor 保持鸿蒙自己的
 *   - 宿主用 iGSI 那种 permissive + test-keys 的 system，SELinux 不挡路
 *
 * 用法（在宿主 root shell 里）：
 *   oh-ns-launch /data/ohos                 # 默认启动 /system/bin/init
 *   oh-ns-launch /data/ohos /system/bin/init --log
 */

#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void die(const char *what) {
    fprintf(stderr, "FAIL %-30s errno=%d (%s)\n", what, errno, strerror(errno));
    _exit(127);
}

static void ensure_dir(const char *p) {
    if (mkdir(p, 0755) < 0 && errno != EEXIST) die(p);
}

static void bind_into(const char *src, const char *root, const char *rel) {
    char dst[512];
    snprintf(dst, sizeof(dst), "%s%s", root, rel);
    ensure_dir(dst);
    if (mount(src, dst, NULL, MS_BIND | MS_REC, NULL) < 0) die(dst);
    printf("INFO bind %-28s -> %s\n", src, dst);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <ohos rootfs> [init path] [args...]\n", argv[0]);
        return 2;
    }
    const char *root = argv[1];
    const char *init = argc > 2 ? argv[2] : "/system/bin/init";

    struct stat st;
    if (stat(root, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "FAIL rootfs 不是目录: %s\n", root);
        return 2;
    }

    printf("INFO uid=%d euid=%d\n", getuid(), geteuid());

    if (unshare(CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWIPC | CLONE_NEWUTS) < 0)
        die("unshare");

    pid_t pid = fork();
    if (pid < 0) die("fork");
    if (pid > 0) {
        int status = 0;
        printf("INFO ohos init pid(namespace) 已启动，宿主侧 pid=%d\n", pid);
        waitpid(pid, &status, 0);
        if (WIFEXITED(status)) printf("INFO ohos init 退出，code=%d\n", WEXITSTATUS(status));
        else if (WIFSIGNALED(status)) printf("INFO ohos init 被信号 %d 终止\n", WTERMSIG(status));
        return 0;
    }

    /* 子进程：namespace 里第一个进程 = PID 1 */
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0) die("make-rprivate");

    bind_into("/dev", root, "/dev");
    bind_into("/sys", root, "/sys");

    char proc[512];
    snprintf(proc, sizeof(proc), "%s/proc", root);
    ensure_dir(proc);
    if (mount("proc", proc, "proc", 0, NULL) < 0) die("mount /proc");

    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s/tmp", root);
    ensure_dir(tmp);
    if (mount("tmpfs", tmp, "tmpfs", 0, "mode=1777") < 0) printf("WARN tmpfs /tmp: %s\n", strerror(errno));

    if (chroot(root) < 0) die("chroot");
    if (chdir("/") < 0) die("chdir");

    char *newargv[64];
    int n = 0;
    newargv[n++] = (char *)init;
    for (int i = 3; i < argc && n < 63; i++) newargv[n++] = argv[i];
    newargv[n] = NULL;

    printf("INFO exec %s (pid1 in ns)\n", init);
    execv(init, newargv);
    die("execv init");
    return 127;
}
