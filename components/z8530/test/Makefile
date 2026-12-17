# The Z8530's test (make -C components/z8530/test test)
Z8530_DIR := ..
BUILD     := build
CFLAGS    := -O2 -g -Wall -Wextra -I$(Z8530_DIR)/include

all: $(BUILD)/z8530_test

$(BUILD)/z8530_test: z8530_test.c $(Z8530_DIR)/z8530.c $(Z8530_DIR)/include/z8530.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) z8530_test.c $(Z8530_DIR)/z8530.c -o $@

test: all
	$(BUILD)/z8530_test

clean:
	rm -rf $(BUILD)

.PHONY: all test clean
