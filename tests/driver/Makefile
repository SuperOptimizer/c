# Real-Makefile smoke test for the cm cc-style driver.
#
# Drives the cm driver as $(CC) exactly the way a normal C project (and kbuild)
# does: per-TU compile with -MD dep generation, -include of the .d fragments,
# and a final link step. Run from the repo root so the driver's relative tool
# defaults (out/cmas, out/cmld, src/rt) resolve; override CC/ARCH as needed.
#
#   make -C tests/driver ARCH=x86_64
#   make -C tests/driver ARCH=aarch64
#
# The built program's exit code is 42.

ROOT    ?= $(CURDIR)/../..
CC      ?= $(ROOT)/out/cmcc
ARCH    ?= x86_64

# The cm driver resolves its sub-tools (cmas/cmld) and the rt dir relative to
# the CWD by default; point them at the repo via env so 'make -C' works.
export CM_AS     ?= $(ROOT)/out/cmas
export CM_LD     ?= $(ROOT)/out/cmld
export CM_RT_DIR ?= $(ROOT)/src/rt

# Self-contained flags (do not inherit host CFLAGS/LDFLAGS).
CFLAGS  := -std=c23 -O1 -g -Iinclude -target $(ARCH)-linux
LDFLAGS :=

SRCS := main.c util.c math_ops.c
OBJS := $(SRCS:.c=.o)
DEPS := $(OBJS:.o=.d)
APP  := app_$(ARCH)

.PHONY: all clean
all: $(APP)

# Link step: $(CC) drives the linker (cmld) with crt0 + objects.
$(APP): $(OBJS)
	$(CC) -target $(ARCH)-linux $(OBJS) -o $@ $(LDFLAGS)

# Pattern rule: compile each TU to .o and emit a .d dep fragment alongside.
%.o: %.c
	$(CC) $(CFLAGS) -MD -MP -c $< -o $@

clean:
	rm -f $(OBJS) $(DEPS) app_x86_64 app_aarch64

-include $(DEPS)
