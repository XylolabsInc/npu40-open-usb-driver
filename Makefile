# SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
# Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

ifneq ($(KERNELRELEASE),)

obj-m := npu40_usb_open.o
npu40_usb_open-y := npu40_core.o npu40_usb.o npu40_proto.o npu40_cma.o npu40_cdev.o
ccflags-y := -I$(src) -I$(src)/uapi -Wall

else

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
UDEV_RULES_DIR ?= /etc/udev/rules.d
UDEV_RULES_FILE := 99-npu40-usb-open.rules

.PHONY: all modules clean install uninstall test

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	if [ -d "$(CURDIR)/tests" ]; then $(MAKE) -C $(CURDIR)/tests clean; fi

install: modules
	$(MAKE) -C $(KDIR) M=$(CURDIR) INSTALL_MOD_PATH=$(DESTDIR) modules_install
	install -d $(DESTDIR)$(UDEV_RULES_DIR)
	install -m 0644 $(CURDIR)/$(UDEV_RULES_FILE) $(DESTDIR)$(UDEV_RULES_DIR)/$(UDEV_RULES_FILE)
	if [ -z "$(DESTDIR)" ]; then \
		depmod -a $(KVER); \
		if command -v udevadm >/dev/null 2>&1; then \
			udevadm control --reload-rules || true; \
			udevadm trigger --subsystem-match=npu40_usb_open || true; \
		fi; \
	fi

uninstall:
	rm -f $(DESTDIR)/lib/modules/$(KVER)/extra/npu40_usb_open.ko*
	rm -f $(DESTDIR)/lib/modules/$(KVER)/updates/npu40_usb_open.ko*
	rm -f $(DESTDIR)$(UDEV_RULES_DIR)/$(UDEV_RULES_FILE)
	if [ -z "$(DESTDIR)" ]; then \
		depmod -a $(KVER); \
		if command -v udevadm >/dev/null 2>&1; then \
			udevadm control --reload-rules || true; \
		fi; \
	fi

test:
	$(MAKE) -C $(CURDIR)/tests test

endif
