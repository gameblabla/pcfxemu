/* Helpers of the pcfx-headless command line: ELF symbols as addresses, conditions on RAM, command scripts that wait for them,
 * contact sheets, and the function table of the profiler build. They only read the machine; nothing here changes its timing. */
#ifndef PCFX_HEADLESS_TOOLS_H
#define PCFX_HEADLESS_TOOLS_H
#include "pcfx_headless.h"
#include <stdbool.h>
#include <stdio.h>

/* ---- symbols (ELF32 little-endian) ---- */
bool pht_elf_load(const char* path);
void pht_free(void);
/* a function's name for a code address, NULL if none covers it */
const char* pht_function(uint32_t pc);

/* ---- a place in RAM: NUMBER or SYMBOL (with or without the leading _), then [+OFFSET] and [.b | .h] (default: a word) ---- */
typedef struct { uint32_t addr; unsigned size; char name[96]; } pht_place_t;
bool pht_place(const char* text, pht_place_t* out);                     /* prints the reason when it fails */
bool pht_read(PCFX_Headless* emu, const pht_place_t* p, uint32_t* value);

/* ---- PLACE OP VALUE; ops == != < <= > >= &  (signed compare when VALUE has a minus sign, else unsigned) ---- */
typedef struct { pht_place_t place; char op[3]; uint32_t value; bool is_signed; } pht_cond_t;
bool pht_cond(const char* place, const char* op, const char* value, pht_cond_t* out);
bool pht_cond_holds(PCFX_Headless* emu, const pht_cond_t* c);

/* ---- --print PLACE[:COUNT] ---- */
bool pht_print(PCFX_Headless* emu, const char* text, FILE* out);

/* ---- --sheet F1,F2,... FILE ---- */
typedef struct pht_sheet pht_sheet_t;
pht_sheet_t* pht_sheet_new(const char* fields);
bool pht_sheet_field(pht_sheet_t* s, PCFX_Headless* emu, uint64_t field);   /* after each field */
bool pht_sheet_write(pht_sheet_t* s, PCFX_Headless* emu, const char* path);
void pht_sheet_free(pht_sheet_t* s);

/* ---- profile (V810_PROFILE builds; elsewhere pht_profile_start() fails) ---- */
bool pht_profile_start(uint32_t from, uint32_t to);      /* before pcfx_headless_create(): both fields are counted */
void pht_profile_report(FILE* out, unsigned top);
bool pht_profile_csv(const char* path);

/* ---- --profile-split: the pictures of a run, one each time a RAM word changes, in fields ---- */
typedef struct { uint64_t field; unsigned fields; } pht_picture_t;
void pht_split_report(FILE* out, const char* name, const pht_picture_t* p, size_t n);
#endif
