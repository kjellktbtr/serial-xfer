# serial-xfer — build the DOS agents and run the test suites.
# SPDX-License-Identifier: GPL-2.0-only

.PHONY: all test lint format clean xc test-xc e2e winx FORCE

WATCOM  ?= /opt/watcom
WCBIN   := $(WATCOM)/binl
XC_ENV  := WATCOM=$(WATCOM) PATH=$(WATCOM)/binl64:$(WCBIN):$$PATH INCLUDE=$(WATCOM)/h
WCL     := $(XC_ENV) $(WCBIN)/wcl
XC_OPTS := -bt=dos -mt -0 -os -s -zq -w=3 -k8192
XC_SRC  := xc.c xc_proto.c xc_uart.c xc_fs.c xc_video.c xc_exec.c xc_sector.c xc_tsr.c

all: XFER.COM

# Assemble the ~2.6 KB DOS agent (flat binary, no linker needed).
XFER.COM: xfercom.asm
	nasm -f bin $< -o $@

# Build the Windows 3.0 (Win16) agent.
#
# It is a Windows application, not a DOS one: small model, 286 instructions and
# the Win16 API, linked against windows.lib.  It speaks the same protocol as
# XC.COM but is scheduled by Windows, so it keeps answering while other Windows
# programs run -- which the DOS agent cannot do.
winx: WINX.EXE

# The window (and T_INFO) show which build is running, so a stale WINX.EXE on a
# real machine is obvious.  The stamp goes in a generated header rather than on
# the compiler command line: quoting a value with spaces through make -> shell
# -> wcl splits the argument and Open Watcom reads the pieces as filenames.
WINX_BUILD    ?= $(shell date -u +%Y-%m-%dT%H:%MZ)$(shell git rev-parse --short HEAD 2>/dev/null | sed 's/^/+g/')
WINX_BUILT_BY ?= $(shell whoami)@$(shell hostname -s)

winx_build.h: FORCE
	@printf '#define WINX_BUILD "%s"\n#define WINX_BUILT_BY "%s"\n' \
	    '$(WINX_BUILD)' '$(WINX_BUILT_BY)' > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

FORCE:

WINX.EXE: winx.c pbpack.c pbpack.h winx_build.h
	$(WCL) -bt=windows -l=windows -ml -2 -zq -w=3 \
	    -i=$(WATCOM)/h/win -k8192 -fe=WINX.EXE winx.c pbpack.c

# Build the C agent (Open Watcom, tiny model, 8086 code).
xc: XC.COM

XC.COM: $(XC_SRC) xc.h
	$(WCL) $(XC_OPTS) -fe=XC.COM $(XC_SRC)

# Emulator-free regression suite for XFER.COM (runs the COM under Unicorn).
test:
	python3 test_com.py

# End-to-end suite for XC.COM: boots it in DOSBox-X (cputype=8086_prefetch)
# with COM1 on a TCP nullmodem and drives it with host.py.  Needs dosbox-x.
e2e: XC.COM
	python3 tests/xc_e2e.py

# Resident-mode test for XC.COM (XC /R, /S, /U under DOSBox-X).
test-xc: XC.COM
	python3 tests/xc_tsr.py

lint:
	ruff check .

format:
	ruff format .

clean:
	rm -f XFER.COM XC.COM WINX.EXE *.o
