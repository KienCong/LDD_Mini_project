ifneq ($(KERNELRELEASE),)
obj-m := sbpipe.o
else
KDIR ?= $(HOME)/linux-5.15.163
KERNEL_ARGS ?=
KFLAGS ?=
GUEST ?= student@localhost
PORT ?= 2222

.PHONY: all module strict load test unload clean clean-module bug-nolock bug-sleeplock

all: module test_sbpipe

module:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" $(KERNEL_ARGS) KCFLAGS="-Wall $(KFLAGS)" modules

strict:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" $(KERNEL_ARGS) W=1 KCFLAGS="-Wall -Wextra $(KFLAGS)" modules

test_sbpipe: test_sbpipe.c
	$(CC) -O2 -g -Wall -Wextra -pthread $< -o $@

load: module
	scp -P $(PORT) sbpipe.ko $(GUEST):~/
	ssh -tt -p $(PORT) $(GUEST) 'sudo insmod ~/sbpipe.ko'

test: all
	scp -P $(PORT) sbpipe.ko test_sbpipe run_tests.sh $(GUEST):~/
	ssh -tt -p $(PORT) $(GUEST) 'sudo bash ~/run_tests.sh'

unload:
	ssh -tt -p $(PORT) $(GUEST) 'if [ -d /sys/module/sbpipe ]; then sudo rmmod sbpipe; fi'

bug-nolock:
	$(MAKE) clean-module
	$(MAKE) module KFLAGS=-DSBPIPE_BUG_NOLOCK

bug-sleeplock:
	$(MAKE) clean-module
	$(MAKE) module KFLAGS=-DSBPIPE_BUG_SLEEP_LOCK

clean-module:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" $(KERNEL_ARGS) clean

clean: clean-module
	$(RM) test_sbpipe
endif
