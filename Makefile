# serial-xfer — build the DOS agents and run the test suites.
# SPDX-License-Identifier: GPL-2.0-only

.PHONY: all test lint format clean xc test-xc e2e winx winx32 FORCE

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

# Two executables from one agent.  The agent itself (winx.c) is identical in
# both; the difference is the serial seam (xcserial.h):
#
#   WINX.EXE    Win16, `in`/`out` on a real 16550.  Windows 3.x on real
#               hardware (an 8086/286/386 in real mode).
#   WINX32.EXE  Win32, CreateFile("COM1") + COMMTIMEOUTS.  Under Wine, and any
#               Windows with the Win32 layer (Win32s, NT, 9x).
#
# They cannot be one binary: CreateFile does not exist in the Win16 API.  See
# xcserial.h for the measurements that ruled out every 16-bit alternative.
WINX_SRC := winx.c pbpack.c

WINX.EXE: $(WINX_SRC) pbpack.h xcserial.h xcfiles.h xcserial_native.c \
          xcfiles_win16.c winx_build.h
	$(WCL) -bt=windows -l=windows -ml -2 -zq -w=3 -dXC_UART_NATIVE \
	    -i=$(WATCOM)/h/win -k8192 -fe=WINX.EXE $(WINX_SRC) \
	    xcserial_native.c xcfiles_win16.c

winx32: WINX32.EXE

# The 32-bit build is MinGW's gcc, not Open Watcom's NT target.  Watcom's Win16
# driver cannot produce it at all (CreateFile does not exist in Win16), and its
# NT target dug a hole that was not worth filling: wlink has no `nt_win` system
# name, `-l=nt` links a console start-up (two starting addresses), and the
# hand-rolled wlink command loses the start-up objects that supply main() and
# the stack probe.  MinGW is installed here and produces a correct PE in one
# command.  The Windows import libraries are therefore not needed either.
CC32    ?= i686-w64-mingw32-gcc
CC32FLAGS ?= -mwindows -O2 -Wall -DWINX_WIN32

winx32: WINX32.EXE

WINX32.EXE: winx.c pbpack.c xcserial_win32.c xcfiles_win32.c winx32main.c \
            pbpack.h xcserial.h xcfiles.h winx_build.h
	$(CC32) $(CC32FLAGS) -o $@ winx.c pbpack.c xcserial_win32.c \
	    xcfiles_win32.c winx32main.c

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
	rm -f XFER.COM XC.COM WINX.EXE WINX32.EXE *.o
