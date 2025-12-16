obj-m := supercamera_v4l2.o

KERNELDIR ?= /lib/modules/$(shell uname -r)/build

all: driver

driver:
	$(MAKE) -C $(KERNELDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KERNELDIR) M=$(PWD) clean
	rm -f *.o *.ko *.mod.c .*.cmd modules.order Module.symvers

install:
	$(MAKE) -C $(KERNELDIR) M=$(PWD) modules_install
	/sbin/depmod -a

.PHONY: all driver clean install
