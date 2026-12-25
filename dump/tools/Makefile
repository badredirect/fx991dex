# Pin-level helpers, built against the uEASE source next to this folder.
# Usage:  make            (on the Pi, from this directory)
#         make UEASE=/root/uEASE-RPi4
#
# These are diagnostics, not needed for a normal dump. They talk to the
# calculator's SSIO pins directly, over the same GPIOs the dump uses.

UEASE   ?= ../uEASE-RPi4
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-parameter -I$(UEASE)/src -I$(UEASE)/src/rpi
COMMON   = $(UEASE)/src/rpi/gpio.c $(UEASE)/src/link.c
LDLIBS  ?= -lpthread

all: pins pulse raw read_id

%: %.c $(COMMON)
	$(CC) $(CFLAGS) $< $(COMMON) -o $@ $(LDLIBS)

clean:
	rm -f pins pulse raw read_id

.PHONY: all clean
