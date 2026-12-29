CROSS ?= aarch64-linux-gnu-
CC := $(CROSS)gcc
# 本地构建用仓库内 include/drm（kernel uapi 头）；CI 里没有这两份头时用 libdrm-dev 的
CFLAGS ?= -O2 -Wall -Wextra -Iinclude -I/usr/include/libdrm
LDFLAGS ?= -static

all: out/drm_probe

out/drm_probe: probe/drm_probe.c
	@mkdir -p out
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ probe/drm_probe.c
	@file $@ 2>/dev/null || true

preflight:
	python3 -m py_compile preflight/check_system.py && echo "preflight OK"

clean:
	rm -rf out

.PHONY: all preflight clean
