# Host build of the component with the emulator's m68kconf.h
COMPONENT := ..
BUILD     := build
CFLAGS    := -O2 -I$(COMPONENT) -I$(COMPONENT)/musashi -I$(COMPONENT)/generated -I$(COMPONENT)/../emudbg/include -DEMUDBG_OFF
SRCS      := $(COMPONENT)/musashi/m68kcpu.c $(COMPONENT)/musashi/m68kdasm.c \
             $(COMPONENT)/musashi/softfloat/softfloat.c $(COMPONENT)/generated/m68kops.c
OBJS      := $(patsubst $(COMPONENT)/%.c,$(BUILD)/%.o,$(SRCS))

run: $(BUILD)/host_test
	./$(BUILD)/host_test

run-prefetch:
	$(MAKE) BUILD=build/prefetch CFLAGS="$(CFLAGS) -DM68K_PREFETCH" run

run-020:
	$(MAKE) BUILD=build/020 CFLAGS="$(CFLAGS) -DM68K_68020" run

# the 68030 with its MMU (the Macs' LC II and LC III, the TT)
run-030:
	$(MAKE) BUILD=build/030 CFLAGS="$(CFLAGS) -DM68K_68030" run
	$(MAKE) BUILD=build/030-fetch CFLAGS="$(CFLAGS) -DM68K_68030 -DM68K_FETCH_CALLBACKS" run

# the Atari ST's: whole 4-cycle bus slots, the divisions' real time, the
# bus error frame's whole address
run-st:
	$(MAKE) BUILD=build/st CFLAGS="$(CFLAGS) -DM68K_BUS_SLOTS -DM68K_DIVIDE_TIMING -DM68K_FAULT_ADDRESS" run
	$(MAKE) BUILD=build/div CFLAGS="$(CFLAGS) -DM68K_DIVIDE_TIMING" run

# one packed dispatch table (M68K_PACKED_TABLE): the plain checks, and the
# ST's options with it
run-packed:
	$(MAKE) BUILD=build/packed CFLAGS="$(CFLAGS) -DM68K_PACKED_TABLE" run
	$(MAKE) BUILD=build/packed-st CFLAGS="$(CFLAGS) -DM68K_PACKED_TABLE -DM68K_PREFETCH -DM68K_BUS_SLOTS -DM68K_DIVIDE_TIMING -DM68K_FAULT_ADDRESS" run

# the machine's own loop (M68K_HOST_LOOP), the 68000's checks and the 68020's
run-hostloop:
	$(MAKE) BUILD=build/hostloop CFLAGS="$(CFLAGS) -DM68K_HOST_LOOP" run
	$(MAKE) BUILD=build/hostloop-020 CFLAGS="$(CFLAGS) -DM68K_HOST_LOOP -DM68K_68020" run

$(BUILD)/host_test: host_test.c $(OBJS)
	$(CC) $(CFLAGS) $^ -lm -o $@

# (m68kcpu.c includes m68kfpu.c)
$(BUILD)/%.o: $(COMPONENT)/%.c $(COMPONENT)/m68kconf.h $(wildcard $(COMPONENT)/musashi/*.h) $(COMPONENT)/musashi/m68kfpu.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c $< -o $@

clean:
	rm -rf $(BUILD)

.PHONY: run run-prefetch run-020 run-030 run-st run-hostloop run-packed clean
