#pragma once
#include "defs.h"
#include <stdint.h>

enum GB_Access_Register_e {
	// 8 bit:
	GB_ACCESS_REGISTER_A,
	GB_ACCESS_REGISTER_F,
	GB_ACCESS_REGISTER_B,
	GB_ACCESS_REGISTER_C,
	GB_ACCESS_REGISTER_D,
	GB_ACCESS_REGISTER_E,
	GB_ACCESS_REGISTER_H,
	GB_ACCESS_REGISTER_L,

	// 16bit:
	GB_ACCESS_REGISTER_AF,
	GB_ACCESS_REGISTER_BC,
	GB_ACCESS_REGISTER_DE,
	GB_ACCESS_REGISTER_HL,
	GB_ACCESS_REGISTER_SP,
	GB_ACCESS_REGISTER_PC,
};

typedef enum GB_Access_Register_e GB_Register_t;

typedef uint8_t (*GB_read_memory_callback_t)(GB_gameboy_t *gb, uint16_t addr, uint8_t data);
typedef bool (*GB_write_memory_callback_t)(GB_gameboy_t *gb, uint16_t addr, uint8_t data); // Return false to prevent the write
void GB_set_read_memory_callback(GB_gameboy_t *gb, GB_read_memory_callback_t callback);
void GB_set_write_memory_callback(GB_gameboy_t *gb, GB_write_memory_callback_t callback);

uint8_t GB_read_memory_without_callbacks(GB_gameboy_t* gb, uint16_t addr, uint8_t *bank);
uint8_t GB_read_memory(GB_gameboy_t *gb, uint16_t addr);
uint8_t GB_safe_read_memory(GB_gameboy_t *gb, uint16_t addr); // Without side effects
void GB_write_memory_without_callbacks(GB_gameboy_t* gb, uint16_t addr, uint8_t *bank, uint8_t value);
void GB_write_memory(GB_gameboy_t *gb, uint16_t addr, uint8_t value);

uint16_t GB_read_register(GB_gameboy_t* gb, GB_Register_t reg);
void GB_write_register(GB_gameboy_t* gb, GB_Register_t reg, uint16_t value);

#ifdef GB_INTERNAL
internal void GB_dma_run(GB_gameboy_t *gb);
internal bool GB_is_dma_active(GB_gameboy_t *gb);
internal void GB_hdma_run(GB_gameboy_t *gb);
internal void GB_trigger_oam_bug(GB_gameboy_t *gb, uint16_t address);
internal uint8_t GB_read_oam(GB_gameboy_t *gb, uint8_t addr);
#endif
