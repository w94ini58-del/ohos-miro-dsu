CROSS ?= aarch64-linux-gnu-
CC := $(CROSS)gcc
# 本地构建用仓库内 include/drm（kernel uapi 头）；CI 里没有这两份头时用 libdrm-dev 的
CFLAGS ?= -O2 -Wall -Wextra -Iinclude -I/usr/include/libdrm -I/usr/include
LDFLAGS ?= -static

BINS := out/drm_probe out/env_probe out/evdev_probe out/oh-ns-launch

all: $(BINS)

out/drm_probe: probe/drm_probe.c
	@mkdir -p out
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

out/env_probe: probe/env_probe.c
	@mkdir -p out
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

out/evdev_probe: probe/evdev_probe.c
	@mkdir -p out
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

out/oh-ns-launch: tools/oh-ns-launch.c
	@mkdir -p out
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

preflight:
	python3 -m py_compile preflight/check_system.py && echo "preflight OK"

clean:
	rm -rf out

.PHONY: all preflight clean
