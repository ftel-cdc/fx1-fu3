# Host test of the Neon video driver (video/neon_video.h). Needs only gcc and make on Linux x86-64: no cross
# toolchain, no hardware. The FX1 backend (platform/fx1/neon_video.c) and the real h264enc core
# (h264enc.c, h264enc_workaround.c) run against a mock encoder that replaces h264enc_hal_neon_fx1.c.
#
#   make test            build and run (-Wall -Wextra -Werror; strict warnings on the wrapper)
#   make sanitize        the same with address and undefined-behaviour sanitizers
#   make BUILD=<dir> ... put the binaries elsewhere (default: ./build, ignored by git)
VIDEO := ../..
DRV := $(VIDEO)/..
ENC := $(VIDEO)/encode
CC ?= gcc
BUILD ?= build

INC := -I. -I$(DRV) -I$(ENC)
BASE := -std=c11 -g -O1 $(INC)
WARN := -Wall -Wextra -Werror
# The SDK copy (encode/) is checked with WARN only; the new code with the strict set as well.
STRICT := $(WARN) -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes
SAN := -fsanitize=address,undefined -fno-sanitize-recover=all

SDK_SRC := $(ENC)/h264enc.c $(ENC)/h264enc_workaround.c
NEW_SRC := $(VIDEO)/platform/fx1/neon_video.c mock_h264enc_hal_neon_fx1.c test_neon_video.c
HDRS := $(VIDEO)/neon_video.h $(VIDEO)/neon_video_device.h $(wildcard $(ENC)/*.h) fx1_fw.h mock_h264enc.h

.PHONY: all test sanitize clean
all: $(BUILD)/test_neon_video

test: $(BUILD)/test_neon_video
	$(BUILD)/test_neon_video

sanitize: $(BUILD)/test_neon_video_san
	$(BUILD)/test_neon_video_san

$(BUILD):
	@mkdir -p $(BUILD)

# $(1) = output, $(2) = extra flags
define link_test
	$(CC) $(BASE) $(WARN) $(2) -c $(ENC)/h264enc.c -o $(1).h264enc.o
	$(CC) $(BASE) $(WARN) $(2) -c $(ENC)/h264enc_workaround.c -o $(1).h264enc_workaround.o
	$(CC) $(BASE) $(STRICT) $(2) -c $(VIDEO)/platform/fx1/neon_video.c -o $(1).neon_video.o
	$(CC) $(BASE) $(STRICT) $(2) -c mock_h264enc_hal_neon_fx1.c -o $(1).mock.o
	$(CC) $(BASE) $(STRICT) $(2) -c test_neon_video.c -o $(1).test.o
	$(CC) $(2) -o $(1) $(1).h264enc.o $(1).h264enc_workaround.o $(1).neon_video.o $(1).mock.o $(1).test.o
endef

$(BUILD)/test_neon_video: $(SDK_SRC) $(NEW_SRC) $(HDRS) | $(BUILD)
	$(call link_test,$@,)

$(BUILD)/test_neon_video_san: $(SDK_SRC) $(NEW_SRC) $(HDRS) | $(BUILD)
	$(call link_test,$@,$(SAN))

clean:
	rm -rf $(BUILD)
