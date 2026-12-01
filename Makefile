CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wpedantic -Iinclude $(shell pkg-config --cflags libusb-1.0)
LDLIBS  += $(shell pkg-config --libs libusb-1.0) -lpthread

BUILD   := build
LIB     := $(BUILD)/libmsi2500.a
TOOLS   := $(BUILD)/msi_info $(BUILD)/msi_rx $(BUILD)/msi_psd $(BUILD)/msi_fm

all: $(LIB) $(TOOLS)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/msi2500.o: src/msi2500.c include/msi2500.h | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(LIB): $(BUILD)/msi2500.o
	ar rcs $@ $^

$(BUILD)/msi_info: tools/msi_info.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

$(BUILD)/msi_rx: tools/msi_rx.c $(LIB)
	$(CC) $(CFLAGS) -o $@ $< $(LIB) $(LDLIBS)

$(BUILD)/msi_psd: tools/msi_psd.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< -lm

$(BUILD)/msi_fm: tools/msi_fm.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< -lm

clean:
	rm -rf $(BUILD)

.PHONY: all clean
