CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -std=gnu11
LDFLAGS ?=

.PHONY: all clean sampler

all: sampler

sampler: pmu-sampler

pmu-sampler: pmu-sampler.c gp104_shm_marker.h
	$(CC) $(CFLAGS) -o $@ pmu-sampler.c $(LDFLAGS)

clean:
	rm -f pmu-sampler
