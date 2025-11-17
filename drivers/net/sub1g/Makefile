# SPDX-License-Identifier: GPL-2.0
# Keep the standalone build used by install.sh.
ifneq ($(KERNELRELEASE),)
ifneq ($(KBUILD_EXTMOD),)
obj-m += cmt2300a.o
else
obj-$(CONFIG_CMT2300A) += cmt2300a.o
endif
else
KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install
	depmod -a

.PHONY: all clean install
endif
