# 外部模块 Kbuild
obj-m += hello.o

KDIR ?= /home/lqc/share/linux-6.12.118
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all clean
