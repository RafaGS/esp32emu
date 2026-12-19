/*
 * Between x86.c and x386.c (the 386's engine): x86.c's public functions
 * hand a 386 over to these.
 */
#pragma once

#include "x86.h"

#if X86_HAS_386
void x386_init(x86_t *c);
int32_t x386_run(x86_t *c, int32_t clocks);
int32_t x386_step(x86_t *c);
void x386_reset(x86_t *c);
void x386_load_seg(x86_t *c, int s, uint16_t sel);
void x386_interrupt(x86_t *c, uint8_t n);
void x386_flush(x86_t *c);
uint32_t x386_get_eflags(const x86_t *c);
void x386_set_eflags(x86_t *c, uint32_t f);
/* Linear addresses (through the page tables while paging is on) */
uint8_t x386_read8(x86_t *c, uint32_t addr);
uint16_t x386_read16(x86_t *c, uint32_t addr);
void x386_write8(x86_t *c, uint32_t addr, uint8_t v);
void x386_write16(x86_t *c, uint32_t addr, uint16_t v);
uint8_t x386_peek8(const x86_t *c, uint32_t addr);
bool x386_poke8(x86_t *c, uint32_t addr, uint8_t v);
#endif
