KDIR  ?= /lib/modules/$(shell uname -r)/build
PWD   := $(shell pwd)

obj-m         := adc_chardev.o
adc_chardev-objs := src/adc_chardev.o
ccflags-y     := -I$(src)/include

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

install: all
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -A

.PHONY: all clean install
