# JD9366 10.1" 800x1280 MIPI-DSI 面板 + 触摸驱动
#
# 用法：
#   make                 # 用当前运行内核的头文件编译
#   make KDIR=/path/build # 指定内核头文件目录
#   make clean
#
# 安装（模块目录 + depmod）由 ../scripts/install.sh 负责，这里只编译。

obj-m += panel-jd9366-800x1280.o
obj-m += jd9366_touch.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	@if [ ! -d "$(KDIR)" ]; then \
		echo "找不到内核头文件目录: $(KDIR)"; \
		echo "请先安装: sudo apt install -y build-essential linux-headers-$$(uname -r)"; \
		exit 1; \
	fi
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	-$(MAKE) -C $(KDIR) M=$(PWD) clean
	@rm -f *.ko *.o *.mod *.mod.c *.symvers *.order .*.cmd
	@rm -rf .tmp_versions

.PHONY: all clean