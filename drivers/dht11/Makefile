export ARCH = arm
export CROSS_COMPILE = arm-buildroot-linux-gnueabihf-

obj-m += dht11_dri.o

# 注意:这里不要再带 /kernel
KDIR := /home/book/100ask_imx6ull-sdk/Linux-4.9.88
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
