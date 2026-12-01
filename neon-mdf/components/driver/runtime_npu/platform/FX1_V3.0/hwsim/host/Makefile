# SPDX-License-Identifier: Apache-2.0
#
# Host build of the FX1 block models. No cross toolchain, no VP -- this is the
# fast iteration loop. The VP self-test runs the SAME .c files.
#
#   make -C hwsim/host run

WORKSPACE ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST)))../../../../..)
CC        ?= gcc
CFLAGS    ?= -std=c99 -O2 -Wall -Wextra -Werror -I.. -DNEON_STUDIO_WORKSPACE=\"$(WORKSPACE)\"
LDLIBS    := -lm

MODELS  := ../fx1_rdu.c ../fx1_vlu.c ../fx1_vpu.c
SM_SRCS := test_hwsim_softmax.c   ../fx1_softmax_seq.c   $(MODELS)
LN_SRCS := test_hwsim_layernorm.c ../fx1_layernorm_seq.c $(MODELS)
GEN     := ../fx1_softmax_coeffs.h ../fx1_softmax_golden.h
LN_GEN  := ../fx1_layernorm_golden.h

all: test_hwsim_softmax test_hwsim_layernorm

# The coefficient banks and the golden vectors are generated, never edited.
# Both come out of the one fitting pass so they can never disagree.
$(GEN) &: ../tools/fit_softmax_poly.py
	python3 $< --coeff ../fx1_softmax_coeffs.h --golden ../fx1_softmax_golden.h

$(LN_GEN): ../tools/gen_layernorm_golden.py
	python3 $< --golden $@

test_hwsim_softmax: $(SM_SRCS) $(GEN)
	$(CC) $(CFLAGS) -o $@ $(SM_SRCS) $(LDLIBS)

test_hwsim_layernorm: $(LN_SRCS) $(LN_GEN)
	$(CC) $(CFLAGS) -o $@ $(LN_SRCS) $(LDLIBS)

run: test_hwsim_softmax test_hwsim_layernorm
	./test_hwsim_softmax
	./test_hwsim_layernorm

clean:
	rm -f test_hwsim_softmax test_hwsim_layernorm

.PHONY: all run clean
