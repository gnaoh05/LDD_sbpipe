obj-m += sbpipe.o

KDIR ?= $(HOME)/linux-5.15.163
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

bad:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	$(MAKE) -C $(KDIR) M=$(PWD) ccflags-y="-DSBPIPE_BAD_LOCK" modules
	cp sbpipe.ko /tmp/sbpipe-bad.ko
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	mv /tmp/sbpipe-bad.ko sbpipe-bad.ko

test:
	$(MAKE) -C tests

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	$(MAKE) -C tests clean
	rm -f sbpipe-bad.ko
