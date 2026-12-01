obj-m += tcp_veloce.o nf_veloce_rx.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

# `modules_prepare` (the WSL2 path) does not generate Module.symvers, so modpost
# cannot check any symbol and aborts. Downgrade those errors to warnings: the
# symbols in question (tcp_register_congestion_control, minmax_running_max,
# jiffies, ...) are all exported by the running kernel.
ifeq ($(wildcard $(KDIR)/Module.symvers),)
MODPOST_WARN := KBUILD_MODPOST_WARN=1
else
MODPOST_WARN :=
endif

.PHONY: all modules check-headers clean load unload info

all: check-headers
	$(MAKE) -C $(KDIR) M=$(PWD) $(MODPOST_WARN) modules

# Kernel-style alias so both `make` and `make modules` work.
modules: all

# Fail early with an actionable message instead of a wall of "make[1]: *** No
# rule to make target .../Makefile" errors when the headers are missing.
check-headers:
	@if [ ! -e "$(KDIR)/Makefile" ]; then \
		echo "ERROR: kernel build tree not found: $(KDIR)"; \
		echo "  Debian/Ubuntu : sudo apt install linux-headers-\$$(uname -r)"; \
		echo "  WSL2 (no headers shipped by Microsoft): bash wsl_setup.sh"; \
		exit 1; \
	fi

clean:
	-$(MAKE) -C $(KDIR) M=$(PWD) clean 2>/dev/null || true

load: all
	sudo insmod tcp_veloce.ko
	-sudo modprobe tcp_bbr 2>/dev/null
	@avail="$$(cat /proc/sys/net/ipv4/tcp_available_congestion_control)"; \
	want=""; \
	for cc in reno cubic bbr veloce; do \
		case " $$avail " in *" $$cc "*) want="$$want $$cc";; esac; \
	done; \
	sudo sysctl -w net.ipv4.tcp_allowed_congestion_control="$$want"
	sudo sysctl -w net.ipv4.tcp_ecn=1

unload:
	-sudo rmmod tcp_veloce

info:
	@echo "available: $$(cat /proc/sys/net/ipv4/tcp_available_congestion_control)"
	@echo "allowed  : $$(cat /proc/sys/net/ipv4/tcp_allowed_congestion_control)"
	@echo "default  : $$(cat /proc/sys/net/ipv4/tcp_congestion_control)"
