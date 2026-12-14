/*
 * Classic TTS engine harness: SoftVoice (tibase32.dll + tieng32.dll /
 * tispan32.dll, the user's own copies, imported at run time; never
 * bundled, copied or uploaded by this code -- the app ships empty).
 *
 * Port of the Python reference harness softvoice_linux.py. API usage
 * follows the open-source svWebspeak host (github.com/seedy60/svWebspeak)
 * and softvoice-sapi5 (MIT, Josh Kennedy):
 * SVOpenSpeech(&handle,0,0,flags,0) with flags = language bit | 8-bit |
 * 11025 Hz; SVSetPersonality(handle,0..19); SVTTS(handle,text,0,...);
 * audio captured by intercepting the engine's waveOutWrite calls and
 * posting MM_WOM_DONE back to its callback window, plus firing its
 * timeSetEvent timer callback, so it refills buffers faster than real
 * time.
 *
 * Guest memory map (identical to the reference harness):
 *   DLLs at their preferred bases (tibase 0x1C000000, tieng 0x1C200000,
 *   tispan 0x1C400000; base relocations are applied if a DLL has to move),
 *   stack 4 MB at 0x20000000, heap arena 64 MB at 0x30000000, import
 *   stubs at 0x40000000, return sentinel at 0x50000000, host scratch
 *   (strings, out-params, CRT _pctype table) at 0x51000000.
 * No FS/TEB setup is needed by this engine build.
 *
 * Import stubs cover the full surface of these DLLs (MSVCRT40 +
 * KERNEL32 + USER32 + WINMM, ~50 functions), including the exact MSVC
 * _pctype bit values -- wrong bits hang the letter-to-sound rules.
 * _initterm is deliberately skipped, as in the reference harness.
 *
 * Audio: 8-bit unsigned PCM, 11025 Hz, mono, 4096-byte waveOut buffers;
 * the final buffer is silence-padded and trailing silence is trimmed
 * (held back during streaming, dropped at the end), matching the
 * reference harness's WAV output sample-for-sample.
 *
 * A fresh guest is built for every utterance, exactly as the reference
 * harness builds a fresh Host per synth(): the engine does not survive
 * SVCloseSpeech/re-open (handle comes back 0, rc 7009), and reusing one
 * guest makes later utterances drift (measured: 64 samples differ by
 * 1 LSB on the second utterance) and eventually fail. Rebuild cost is
 * the uc_open/map/DllMain/OpenSpeech path; DLL bytes are cached at
 * classic_load so no file I/O is repeated. Cancel/fault/timeout use
 * the same discard-and-rebuild path.
 *
 * Test hooks (environment, off by default): CLASSIC_DEBUG=1 logs import
 * calls to stderr; CLASSIC_SV_FORCE_RELOC=1 loads the DLLs at shifted
 * bases to exercise base relocations.
 *
 * Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "classic_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unicorn/unicorn.h>
#include <unicorn/x86.h>

#define STACK_ADDR   0x20000000u
#define STACK_SZ     0x400000u
#define HEAP_ADDR    0x30000000u
#define HEAP_SZ      0x4000000u
#define STUB_ADDR    0x40000000u
#define STUB_SZ      0x100000u
#define SENTINEL     0x50000000u
#define DATA_ADDR    0x51000000u
#define DATA_SZ      0x100000u
#define MAX_DLL_SIZE (16u * 1024 * 1024)
#define MAX_TEXT     512 /* measured: 514 chars render, 520 produce no audio; 512 is the safe bound */
#define LOAD_DEADLINE_S  30.0
#define SYNTH_DEADLINE_S 90.0

/* MSVC _pctype table for c = -1..255, generated to match the reference
 * harness exactly (UPPER=1 LOWER=2 DIGIT=4 SPACE=8 PUNCT=16 CONTROL=32
 * BLANK=64 HEX=128, with the reference's Latin-1 classification). */
static const uint16_t pctype_table[257] = {
    0x00,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x68,0x28,0x28,0x28,0x28,0x20,
    0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x28,0x28,0x28,
    0x28,0x48,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,
    0x10,0x84,0x84,0x84,0x84,0x84,0x84,0x84,0x84,0x84,0x84,0x10,0x10,0x10,0x10,0x10,
    0x10,0x10,0x81,0x81,0x81,0x81,0x81,0x81,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x10,0x10,0x10,0x10,
    0x10,0x10,0x82,0x82,0x82,0x82,0x82,0x82,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x10,0x10,0x10,0x10,
    0x30,0x10,0x10,0x10,0x10,0x10,0x08,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,
    0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,
    0x10,0x08,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x02,0x10,0x10,0x10,0x10,
    0x10,0x10,0x10,0x04,0x04,0x10,0x02,0x10,0x10,0x10,0x04,0x02,0x10,0x00,0x00,0x00,
    0x10,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x10,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x10,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,
};

typedef struct {
    char *name;       /* NULL for ordinal-only exports */
    uint32_t addr;    /* absolute guest address */
    uint32_t ordinal; /* export ordinal (base + index) */
} sv_export;

typedef struct {
    char *name_lower;      /* file basename, lower-cased */
    char *canonical_lower; /* e.g. "tieng32.dll" even if renamed */
    uint32_t base;
    uint32_t size_of_image;
    uint32_t entry;
    sv_export *exports;
    int n_exports;
} sv_dll;

typedef struct { uint32_t addr, size; } sv_block;
typedef struct { uint32_t hwnd, msg, wparam, lparam; } sv_message;
typedef struct { uint32_t id, callback, user, delay, type; } sv_timer;
typedef struct { uint32_t handle; FILE *file; } sv_file;

typedef enum {
    STOP_NONE, STOP_CANCEL, STOP_TIMEOUT, STOP_GUARD
} stop_reason;

typedef struct {
    classic_engine *engine;
    uc_engine *uc;
    int built;   /* guest built and speech opened */
    int dirty;   /* discard and rebuild before next use */
    char language[3]; /* "en" / "es", from the language file name */
    uint8_t *base_data, *lang_data; /* cached DLL bytes from classic_load */
    size_t base_size, lang_size;
    int guest_fresh; /* built and not yet used for an utterance */
    sv_dll dlls[4];
    int n_dlls;
    sv_dll *base_dll;
    sv_dll *lang_dll;
    uint32_t handle;
    /* Heap arena */
    uint32_t heap_ptr;
    sv_block *allocs; int n_allocs, cap_allocs;
    sv_block *free_list; int n_free, cap_free;
    /* Import stubs: stub i lives at STUB_ADDR + 16*i */
    struct { char dll[32]; char name[64]; } *stubs;
    int n_stubs, cap_stubs;
    /* Host scratch */
    uint32_t data_ptr, pctype_addr, pctype_ptr_addr, mbcur_addr;
    /* Audio capture with trailing-silence holdback */
    uint8_t *hold; size_t hold_len, hold_cap;
    uint64_t captured_total;
    int wave_rate, wave_bits, wave_channels;
    double gain;
    int16_t *scratch; size_t scratch_cap;
    /* Window / timer emulation */
    uint32_t cb_wnd, wndproc, sync_msg;
    sv_message *messages; int msg_head, msg_count, msg_cap;
    sv_timer *timers; int n_timers, cap_timers;
    uint32_t vtime;
    int wo_count;
    sv_file files[16];
    /* Diagnostics / watchdog */
    char unhandled[160];
    int unhandled_count;
    stop_reason stop;
    double deadline;
    uint64_t block_counter;
    int debug;
    classic_status load_status;
} sv_state;

/* ---------------- guest memory helpers ---------------- */

static int guest_read(sv_state *st, uint32_t addr, void *buf, size_t len) {
    return uc_mem_read(st->uc, addr, buf, len) == UC_ERR_OK;
}
static int guest_write(sv_state *st, uint32_t addr, const void *buf,
                       size_t len) {
    return uc_mem_write(st->uc, addr, buf, len) == UC_ERR_OK;
}
static uint32_t rd32(sv_state *st, uint32_t addr) {
    uint32_t v = 0;
    guest_read(st, addr, &v, 4);
    return v;
}
static void wr32(sv_state *st, uint32_t addr, uint32_t v) {
    guest_write(st, addr, &v, 4);
}

/* Read a NUL-terminated guest string, at most maxlen bytes examined
 * (reference: read_cstr(addr, maxlen)). Returns length stored in buf
 * (buf must hold maxlen+1). Unreadable memory truncates the string. */
static size_t read_cstr(sv_state *st, uint32_t addr, size_t maxlen,
                        char *buf) {
    size_t n = 0;
    if (!addr) { buf[0] = 0; return 0; }
    while (n < maxlen) {
        size_t chunk = maxlen - n;
        if (chunk > 256) chunk = 256;
        if (!guest_read(st, addr + (uint32_t)n, buf + n, chunk)) break;
        char *nul = memchr(buf + n, 0, chunk);
        if (nul) { n = (size_t)(nul - buf); break; }
        n += chunk;
    }
    buf[n] = 0;
    return n;
}

static uint32_t write_cstr(sv_state *st, const uint8_t *bytes, size_t len) {
    uint32_t addr = st->data_ptr;
    st->data_ptr += (uint32_t)((len + 1 + 15) & ~(size_t)15);
    guest_write(st, addr, bytes, len);
    uint8_t zero = 0;
    guest_write(st, addr + (uint32_t)len, &zero, 1);
    return addr;
}

/* ---------------- heap arena (reference allocator) ---------------- */

static int block_push(sv_block **arr, int *n, int *cap, sv_block b) {
    if (*n == *cap) {
        int ncap = *cap ? *cap * 2 : 64;
        sv_block *grown = realloc(*arr, (size_t)ncap * sizeof(sv_block));
        if (!grown) return 0;
        *arr = grown; *cap = ncap;
    }
    (*arr)[(*n)++] = b;
    return 1;
}

static void guest_zero(sv_state *st, uint32_t addr, uint32_t size) {
    static const uint8_t zeros[4096];
    while (size) {
        uint32_t chunk = size > sizeof(zeros) ? sizeof(zeros) : size;
        if (!guest_write(st, addr, zeros, chunk)) return;
        addr += chunk; size -= chunk;
    }
}

static uint32_t guest_alloc(sv_state *st, uint32_t size) {
    if (size < 16) size = 16;
    size = (size + 15) & ~15u;
    for (int i = 0; i < st->n_free; i++) {
        if (st->free_list[i].size >= size) {
            sv_block b = st->free_list[i];
            memmove(&st->free_list[i], &st->free_list[i + 1],
                    (size_t)(st->n_free - i - 1) * sizeof(sv_block));
            st->n_free--;
            if (b.size > size + 64)
                block_push(&st->free_list, &st->n_free, &st->cap_free,
                           (sv_block){b.addr + size, b.size - size});
            block_push(&st->allocs, &st->n_allocs, &st->cap_allocs,
                       (sv_block){b.addr, size});
            guest_zero(st, b.addr, size);
            return b.addr;
        }
    }
    if (st->heap_ptr + size > HEAP_ADDR + HEAP_SZ ||
        st->heap_ptr + size < st->heap_ptr) {
        snprintf(st->unhandled, sizeof(st->unhandled),
                 "guest heap exhausted");
        st->unhandled_count++;
        return 0;
    }
    uint32_t addr = st->heap_ptr;
    st->heap_ptr += size;
    block_push(&st->allocs, &st->n_allocs, &st->cap_allocs,
               (sv_block){addr, size});
    guest_zero(st, addr, size);
    return addr;
}

static void guest_free(sv_state *st, uint32_t addr) {
    for (int i = 0; i < st->n_allocs; i++) {
        if (st->allocs[i].addr == addr) {
            block_push(&st->free_list, &st->n_free, &st->cap_free,
                       st->allocs[i]);
            memmove(&st->allocs[i], &st->allocs[i + 1],
                    (size_t)(st->n_allocs - i - 1) * sizeof(sv_block));
            st->n_allocs--;
            return;
        }
    }
}

static uint32_t guest_alloc_size(sv_state *st, uint32_t addr) {
    for (int i = 0; i < st->n_allocs; i++)
        if (st->allocs[i].addr == addr) return st->allocs[i].size;
    return 0;
}

/* ---------------- PE parsing / loading ---------------- */

typedef struct {
    const uint8_t *data;
    size_t size;
    uint32_t image_base, entry_rva, size_of_image, size_of_headers;
    uint16_t n_sections;
    const uint8_t *sections; /* 40 bytes each */
    uint32_t dir_rva[16], dir_size[16];
} pe_image;

static uint16_t pe_u16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}
static uint32_t pe_u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static int pe_parse(pe_image *pe, const uint8_t *data, size_t size) {
    memset(pe, 0, sizeof(*pe));
    pe->data = data;
    pe->size = size;
    if (size < 0x40 || data[0] != 'M' || data[1] != 'Z') return 0;
    uint32_t lfanew = pe_u32(data + 0x3C);
    if (lfanew > size - 24 || memcmp(data + lfanew, "PE\0\0", 4) != 0)
        return 0;
    const uint8_t *coff = data + lfanew + 4;
    if (pe_u16(coff) != 0x14C) return 0; /* i386 */
    pe->n_sections = pe_u16(coff + 2);
    uint16_t opt_size = pe_u16(coff + 16);
    const uint8_t *opt = coff + 20;
    if (pe->n_sections > 96 || opt_size < 96 ||
        (size_t)(opt - data) + opt_size > size)
        return 0;
    if (pe_u16(opt) != 0x10B) return 0; /* PE32 */
    pe->entry_rva = pe_u32(opt + 16);
    pe->image_base = pe_u32(opt + 28);
    pe->size_of_image = pe_u32(opt + 56);
    pe->size_of_headers = pe_u32(opt + 60);
    if (pe->size_of_image == 0 || pe->size_of_image > 64u * 1024 * 1024)
        return 0;
    uint32_t n_dirs = pe_u32(opt + 92);
    for (uint32_t i = 0; i < 16 && i < n_dirs; i++) {
        if (96 + i * 8 + 8 > opt_size) break;
        pe->dir_rva[i] = pe_u32(opt + 96 + i * 8);
        pe->dir_size[i] = pe_u32(opt + 96 + i * 8 + 4);
    }
    pe->sections = opt + opt_size;
    if ((size_t)(pe->sections - data) + (size_t)pe->n_sections * 40 > size)
        return 0;
    return 1;
}

/* File offset for an RVA, or -1. Mirrors pefile's view: headers map
 * 1:1, sections map their raw data. */
static int64_t pe_rva_offset(const pe_image *pe, uint32_t rva) {
    if (rva < pe->size_of_headers && rva < pe->size) return rva;
    for (int i = 0; i < pe->n_sections; i++) {
        const uint8_t *s = pe->sections + i * 40;
        uint32_t va = pe_u32(s + 12), raw_size = pe_u32(s + 16);
        uint32_t raw_ptr = pe_u32(s + 20);
        if (rva >= va && rva < va + raw_size) {
            uint32_t off = raw_ptr + (rva - va);
            return off < pe->size ? (int64_t)off : -1;
        }
    }
    return -1;
}

static const uint8_t *pe_rva_ptr(const pe_image *pe, uint32_t rva,
                                 size_t need) {
    int64_t off = pe_rva_offset(pe, rva);
    if (off < 0 || (size_t)off + need > pe->size) return NULL;
    return pe->data + off;
}

static char *lower_dup(const char *s) {
    char *p = classic_strdup(s);
    if (p) for (char *q = p; *q; q++) *q = (char)tolower((unsigned char)*q);
    return p;
}

static int range_overlaps(uint32_t a, uint32_t asz, uint32_t b, uint32_t bsz) {
    return a < b + bsz && b < a + asz;
}

static uint32_t choose_base(sv_state *st, const pe_image *pe) {
    uint32_t size = (pe->size_of_image + 0xFFF) & ~0xFFFu;
    uint32_t preferred = pe->image_base;
    const char *force = getenv("CLASSIC_SV_FORCE_RELOC");
    if (force && force[0] == '1') preferred += 0x1000000u;
    static const struct { uint32_t addr, size; } reserved[] = {
        {STACK_ADDR, STACK_SZ}, {HEAP_ADDR, HEAP_SZ},
        {STUB_ADDR, STUB_SZ},   {SENTINEL, 0x1000},
        {DATA_ADDR, DATA_SZ},
    };
    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t base = attempt == 0 ? preferred
                                     : 0x10000000u + (uint32_t)st->n_dlls * 0x1000000u;
        if (base == 0 || base + size < base) continue;
        int clash = 0;
        for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++)
            if (range_overlaps(base, size, reserved[i].addr, reserved[i].size))
                clash = 1;
        for (int i = 0; i < st->n_dlls; i++)
            if (range_overlaps(base, size, st->dlls[i].base,
                               (st->dlls[i].size_of_image + 0xFFF) & ~0xFFFu))
                clash = 1;
        if (!clash) return base;
    }
    return 0;
}

static uint32_t make_stub(sv_state *st, const char *dll, const char *name) {
    if (strcmp(name, "_adjust_fdiv") == 0)
        return st->mbcur_addr; /* data import: any writable int */
    if (st->n_stubs == st->cap_stubs) {
        int ncap = st->cap_stubs ? st->cap_stubs * 2 : 128;
        void *grown = realloc(st->stubs, (size_t)ncap * sizeof(*st->stubs));
        if (!grown) return SENTINEL;
        st->stubs = grown;
        st->cap_stubs = ncap;
    }
    int idx = st->n_stubs++;
    snprintf(st->stubs[idx].dll, sizeof(st->stubs[idx].dll), "%s", dll);
    snprintf(st->stubs[idx].name, sizeof(st->stubs[idx].name), "%s", name);
    uint32_t addr = STUB_ADDR + (uint32_t)idx * 16;
    uint8_t code[16];
    code[0] = 0xC3; /* ret; the code hook intercepts before it runs */
    memset(code + 1, 0x90, 15);
    guest_write(st, addr, code, sizeof(code));
    return addr;
}

/* Map one DLL, apply relocations if it moved, resolve imports to stubs,
 * record exports. Returns the sv_dll or NULL (error already recorded). */
static sv_dll *load_dll(classic_engine *engine, sv_state *st,
                        const char *path, const char *canonical,
                        const uint8_t *data, size_t size) {
    pe_image pe;
    if (!pe_parse(&pe, data, size)) {
        st->load_status = classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                     "SoftVoice: '%s' is not a 32-bit x86 PE DLL",
                     classic_basename(path));
        return NULL;
    }
    if (st->n_dlls >= 4) {
        classic_fail(engine, CLASSIC_ERR_ENGINE_ERROR,
                     "SoftVoice: too many DLLs");
        return NULL;
    }
    uint32_t base = choose_base(st, &pe);
    uint32_t map_size = (pe.size_of_image + 0xFFF) & ~0xFFFu;
    if (!base || uc_mem_map(st->uc, base, map_size, UC_PROT_ALL) != UC_ERR_OK) {
        classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                     "SoftVoice: cannot map '%s' in guest memory",
                     classic_basename(path));
        return NULL;
    }
    size_t hdr = pe.size_of_headers < size ? pe.size_of_headers : size;
    guest_write(st, base, data, hdr);
    for (int i = 0; i < pe.n_sections; i++) {
        const uint8_t *s = pe.sections + i * 40;
        uint32_t va = pe_u32(s + 12), raw_size = pe_u32(s + 16);
        uint32_t raw_ptr = pe_u32(s + 20), vsize = pe_u32(s + 8);
        uint32_t n = raw_size;
        if (vsize && n > vsize) n = vsize;
        if (raw_ptr >= size) continue;
        if (n > size - raw_ptr) n = (uint32_t)(size - raw_ptr);
        if (n) guest_write(st, base + va, data + raw_ptr, n);
    }
    /* Base relocations if we could not use the preferred base. */
    if (base != pe.image_base && pe.dir_rva[5]) {
        int32_t delta = (int32_t)(base - pe.image_base);
        uint32_t rva = pe.dir_rva[5];
        uint32_t end = rva + pe.dir_size[5];
        while (rva + 8 <= end) {
            const uint8_t *blk = pe_rva_ptr(&pe, rva, 8);
            if (!blk) break;
            uint32_t page = pe_u32(blk), blk_size = pe_u32(blk + 4);
            if (blk_size < 8) break;
            for (uint32_t off = 8; off + 2 <= blk_size; off += 2) {
                const uint8_t *e = pe_rva_ptr(&pe, rva + off, 2);
                if (!e) break;
                uint16_t entry = pe_u16(e);
                int type = entry >> 12;
                if (type == 3) { /* HIGHLOW */
                    uint32_t addr = base + page + (entry & 0xFFF);
                    wr32(st, addr, rd32(st, addr) + (uint32_t)delta);
                } else if (type != 0) {
                    classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                                 "SoftVoice: '%s' needs unsupported "
                                 "relocation type %d",
                                 classic_basename(path), type);
                    return NULL;
                }
            }
            rva += blk_size;
        }
    }
    sv_dll *dll = &st->dlls[st->n_dlls];
    memset(dll, 0, sizeof(*dll));
    dll->name_lower = lower_dup(classic_basename(path));
    dll->canonical_lower = lower_dup(canonical);
    dll->base = base;
    dll->size_of_image = pe.size_of_image;
    dll->entry = base + pe.entry_rva;
    st->n_dlls++;

    /* Exports. */
    if (pe.dir_rva[0]) {
        const uint8_t *exp = pe_rva_ptr(&pe, pe.dir_rva[0], 40);
        if (exp) {
            uint32_t ordinal_base = pe_u32(exp + 16);
            uint32_t n_funcs = pe_u32(exp + 20);
            uint32_t n_names = pe_u32(exp + 24);
            uint32_t addr_funcs = pe_u32(exp + 28);
            uint32_t addr_names = pe_u32(exp + 32);
            uint32_t addr_ordinals = pe_u32(exp + 36);
            if (n_funcs > 4096) n_funcs = 4096;
            dll->exports = calloc(n_funcs ? n_funcs : 1, sizeof(sv_export));
            dll->n_exports = (int)n_funcs;
            for (uint32_t i = 0; i < n_funcs; i++) {
                const uint8_t *f = pe_rva_ptr(&pe, addr_funcs + i * 4, 4);
                uint32_t rva = f ? pe_u32(f) : 0;
                /* Forwarder RVAs point inside the export directory;
                 * the reference harness would treat them as code.
                 * Mark them absent so lookup fails loudly instead. */
                if (rva >= pe.dir_rva[0] &&
                    rva < pe.dir_rva[0] + pe.dir_size[0])
                    rva = 0;
                dll->exports[i].addr = rva ? base + rva : 0;
                dll->exports[i].ordinal = ordinal_base + i;
            }
            for (uint32_t i = 0; i < n_names; i++) {
                const uint8_t *np = pe_rva_ptr(&pe, addr_names + i * 4, 4);
                const uint8_t *op =
                    pe_rva_ptr(&pe, addr_ordinals + i * 2, 2);
                if (!np || !op) break;
                uint16_t idx = pe_u16(op);
                if (idx >= n_funcs) continue;
                int64_t off = pe_rva_offset(&pe, pe_u32(np));
                if (off < 0) continue;
                const char *name = (const char *)data + off;
                size_t maxlen = size - (size_t)off;
                size_t len = 0;
                while (len < maxlen && name[len]) len++;
                dll->exports[idx].name = malloc(len + 1);
                if (dll->exports[idx].name) {
                    memcpy(dll->exports[idx].name, name, len);
                    dll->exports[idx].name[len] = 0;
                }
            }
        }
    }

    /* Imports -> stubs. */
    if (pe.dir_rva[1]) {
        for (uint32_t d = 0;; d++) {
            const uint8_t *desc =
                pe_rva_ptr(&pe, pe.dir_rva[1] + d * 20, 20);
            if (!desc) break;
            uint32_t oft = pe_u32(desc), name_rva = pe_u32(desc + 12);
            uint32_t ft = pe_u32(desc + 16);
            if (!oft && !name_rva && !ft) break;
            char dll_name[64] = "?";
            int64_t noff = pe_rva_offset(&pe, name_rva);
            if (noff >= 0)
                snprintf(dll_name, sizeof(dll_name), "%s",
                         (const char *)data + noff);
            uint32_t thunk_rva = oft ? oft : ft;
            for (uint32_t i = 0; i < 4096; i++) {
                const uint8_t *t = pe_rva_ptr(&pe, thunk_rva + i * 4, 4);
                if (!t) break;
                uint32_t value = pe_u32(t);
                if (!value) break;
                char imp_name[64];
                if (value & 0x80000000u) {
                    snprintf(imp_name, sizeof(imp_name), "ord%u",
                             value & 0xFFFF);
                } else {
                    int64_t off = pe_rva_offset(&pe, value + 2);
                    if (off < 0) break;
                    snprintf(imp_name, sizeof(imp_name), "%s",
                             (const char *)data + off);
                }
                uint32_t stub = make_stub(st, dll_name, imp_name);
                wr32(st, base + ft + i * 4, stub);
            }
        }
    }
    return dll;
}

static uint32_t find_export(sv_dll *dll, const char *decorated,
                            const char *plain) {
    if (!dll) return 0;
    for (int pass = 0; pass < 2; pass++) {
        const char *want = pass == 0 ? decorated : plain;
        if (!want) continue;
        for (int i = 0; i < dll->n_exports; i++)
            if (dll->exports[i].name &&
                strcmp(dll->exports[i].name, want) == 0)
                return dll->exports[i].addr;
    }
    return 0;
}

/* ---------------- guest calls ---------------- */

typedef enum { CALL_OK, CALL_CANCELLED, CALL_TIMEOUT, CALL_FAULT } call_result;

static call_result guest_call(sv_state *st, uint32_t addr,
                              const uint32_t *args, int nargs,
                              uint32_t *eax_out, uc_err *fault) {
    uint32_t esp = STACK_ADDR + STACK_SZ - 0x1000;
    for (int i = nargs - 1; i >= 0; i--) {
        esp -= 4;
        wr32(st, esp, args[i]);
    }
    esp -= 4;
    wr32(st, esp, SENTINEL);
    uint32_t v = esp;
    uc_reg_write(st->uc, UC_X86_REG_ESP, &v);
    v = STACK_ADDR + STACK_SZ - 0x800;
    uc_reg_write(st->uc, UC_X86_REG_EBP, &v);
    st->stop = STOP_NONE;
    /* Reference harness: 15 s per guest call. Allow 30 s here so a long
     * chunk's synchronous render survives a slow (interpreter) host,
     * still bounded by the overall synthesis deadline. */
    uint64_t timeout_us = 30000000;
    if (st->deadline) {
        double remain = st->deadline - classic_now();
        if (remain <= 0) {
            st->dirty = 1;
            return CALL_TIMEOUT;
        }
        uint64_t remain_us = (uint64_t)(remain * 1e6);
        if (remain_us < timeout_us) timeout_us = remain_us;
    }
    uc_err err = uc_emu_start(st->uc, addr, SENTINEL, timeout_us, 0);
    if (eax_out) {
        uint32_t eax = 0;
        uc_reg_read(st->uc, UC_X86_REG_EAX, &eax);
        *eax_out = eax;
    }
    if (err != UC_ERR_OK) {
        *fault = err;
        st->dirty = 1;
        return CALL_FAULT;
    }
    if (classic_cancelled(st->engine) || st->stop == STOP_CANCEL) {
        st->dirty = 1;
        return CALL_CANCELLED;
    }
    uint32_t eip = 0;
    uc_reg_read(st->uc, UC_X86_REG_EIP, &eip);
    if (eip != SENTINEL) {
        st->dirty = 1;
        if (st->stop == STOP_GUARD) {
            *fault = UC_ERR_EXCEPTION;
            return CALL_FAULT;
        }
        return CALL_TIMEOUT; /* uc timeout expiry or deadline hook */
    }
    return CALL_OK;
}

static classic_status call_status(classic_engine *engine, sv_state *st,
                                  call_result r, uc_err fault,
                                  const char *what) {
    switch (r) {
    case CALL_OK: return CLASSIC_OK;
    case CALL_CANCELLED:
        return classic_fail(engine, CLASSIC_ERR_CANCELLED,
                            "SoftVoice: cancelled during %s", what);
    case CALL_TIMEOUT:
        return classic_fail(engine, CLASSIC_ERR_TIMEOUT,
                            "SoftVoice: watchdog timeout during %s", what);
    case CALL_FAULT:
    default:
        if (st->unhandled_count && st->unhandled[0])
            return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                                "SoftVoice: guest fault during %s (%s)",
                                what, st->unhandled);
        return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                            "SoftVoice: guest fault during %s: %s",
                            what, uc_strerror(fault));
    }
}

/* ---------------- message / timer pump ---------------- */

static void queue_message(sv_state *st, uint32_t hwnd, uint32_t msg,
                          uint32_t wp, uint32_t lp) {
    if (st->msg_head + st->msg_count == st->msg_cap) {
        if (st->msg_head > 0) {
            memmove(st->messages, st->messages + st->msg_head,
                    (size_t)st->msg_count * sizeof(sv_message));
            st->msg_head = 0;
        } else {
            int ncap = st->msg_cap ? st->msg_cap * 2 : 64;
            sv_message *grown =
                realloc(st->messages, (size_t)ncap * sizeof(sv_message));
            if (!grown) return;
            st->messages = grown;
            st->msg_cap = ncap;
        }
    }
    st->messages[st->msg_head + st->msg_count++] =
        (sv_message){hwnd, msg, wp, lp};
}

/* Deliver queued window messages + timer callbacks until quiet,
 * exactly as the reference pump(): each round drains messages, then
 * fires every timer (periodic ones stay, one-shots are removed). */
static classic_status pump(classic_engine *engine, sv_state *st, int rounds) {
    for (int round = 0; round < rounds; round++) {
        int did = 0;
        while (st->msg_count > 0) {
            sv_message m = st->messages[st->msg_head++];
            st->msg_count--;
            if (st->msg_count == 0) st->msg_head = 0;
            if (st->wndproc) {
                uint32_t args[4] = {m.hwnd, m.msg, m.wparam, m.lparam};
                uc_err fault;
                call_result r =
                    guest_call(st, st->wndproc, args, 4, NULL, &fault);
                if (r != CALL_OK)
                    return call_status(engine, st, r, fault,
                                       "window message delivery");
                did = 1;
            }
            if (classic_cancelled(engine))
                return classic_fail(engine, CLASSIC_ERR_CANCELLED,
                                    "SoftVoice: cancelled");
        }
        /* Snapshot timers: callbacks may kill/create timers. */
        int n = st->n_timers;
        sv_timer *snapshot = malloc((size_t)(n ? n : 1) * sizeof(sv_timer));
        if (!snapshot)
            return classic_fail(engine, CLASSIC_ERR_NO_MEMORY,
                                "SoftVoice: out of memory");
        if (n > 0)
            memcpy(snapshot, st->timers, (size_t)n * sizeof(sv_timer));
        for (int i = 0; i < n; i++) {
            st->vtime += snapshot[i].delay;
            uint32_t args[5] = {snapshot[i].id, 0, snapshot[i].user, 0, 0};
            uc_err fault;
            call_result r = guest_call(st, snapshot[i].callback, args, 5,
                                       NULL, &fault);
            if (r != CALL_OK) {
                free(snapshot);
                return call_status(engine, st, r, fault, "timer callback");
            }
            did = 1;
            if (!(snapshot[i].type & 1)) { /* one-shot: remove */
                for (int j = 0; j < st->n_timers; j++) {
                    if (st->timers[j].id == snapshot[i].id) {
                        memmove(&st->timers[j], &st->timers[j + 1],
                                (size_t)(st->n_timers - j - 1) *
                                    sizeof(sv_timer));
                        st->n_timers--;
                        break;
                    }
                }
            }
            if (classic_cancelled(engine)) {
                free(snapshot);
                return classic_fail(engine, CLASSIC_ERR_CANCELLED,
                                    "SoftVoice: cancelled");
            }
        }
        free(snapshot);
        if (!did) break;
    }
    return CLASSIC_OK;
}

/* ---------------- audio capture ---------------- */

/* Append captured PCM, emitting everything up to the last non-silent
 * sample; the silent tail is held back and dropped at utterance end
 * (final-buffer padding trim, as the reference WAV writer). */
static void capture_pcm(sv_state *st, const uint8_t *data, size_t len) {
    st->captured_total += len;
    if (st->hold_len + len > st->hold_cap) {
        size_t ncap = st->hold_cap ? st->hold_cap : 8192;
        while (ncap < st->hold_len + len) ncap *= 2;
        uint8_t *grown = realloc(st->hold, ncap);
        if (!grown) return;
        st->hold = grown;
        st->hold_cap = ncap;
    }
    memcpy(st->hold + st->hold_len, data, len);
    st->hold_len += len;

    int sample_bytes = st->wave_bits == 16 ? 2 : 1;
    size_t samples = st->hold_len / (size_t)sample_bytes;
    size_t last = 0;
    int any = 0;
    for (size_t i = 0; i < samples; i++) {
        int silent = sample_bytes == 1
                         ? st->hold[i] == 128
                         : (st->hold[i * 2] == 0 && st->hold[i * 2 + 1] == 0);
        if (!silent) { last = i; any = 1; }
    }
    if (!any) return;
    size_t emit_samples = last + 1;
    if (st->scratch_cap < emit_samples) {
        int16_t *grown =
            realloc(st->scratch, emit_samples * sizeof(int16_t));
        if (!grown) return;
        st->scratch = grown;
        st->scratch_cap = emit_samples;
    }
    int rate = st->wave_rate ? st->wave_rate : 11025;
    if (sample_bytes == 1) {
        classic_emit_u8(st->engine, st->hold, emit_samples, rate, st->gain,
                        st->scratch);
    } else {
        for (size_t i = 0; i < emit_samples; i++) {
            int16_t s = (int16_t)(st->hold[i * 2] | st->hold[i * 2 + 1] << 8);
            double v = s * st->gain;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            st->scratch[i] = (int16_t)lrint(v);
        }
        classic_emit(st->engine, st->scratch, emit_samples, rate);
    }
    size_t emit_bytes = emit_samples * (size_t)sample_bytes;
    memmove(st->hold, st->hold + emit_bytes, st->hold_len - emit_bytes);
    st->hold_len -= emit_bytes;
}

/* ---------------- import implementations ---------------- */

static uint32_t arg_at(sv_state *st, uint32_t base, int i) {
    return rd32(st, base + 4u * (uint32_t)i);
}

#define A(i) arg_at(st, ab, i)

/* Returns stack words to pop (stdcall) -- 0 for cdecl CRT functions,
 * whose caller cleans up -- and the EAX result. Mirrors the reference
 * handle_import() case by case. */
static int handle_import(sv_state *st, const char *dll, const char *name,
                         uint32_t ab, uint32_t *result) {
    *result = 0;
    if (st->debug)
        fprintf(stderr, "  import %s!%s args=%u,%u,%u,%u\n", dll, name,
                A(0), A(1), A(2), A(3));

    /* --- CRT (cdecl: nargs = 0) --- */
    if (!strcmp(name, "malloc")) { *result = guest_alloc(st, A(0)); return 0; }
    if (!strcmp(name, "calloc")) {
        uint64_t n = (uint64_t)A(0) * A(1);
        *result = guest_alloc(st, n > 0x7FFFFFFF ? 0 : (uint32_t)n);
        return 0;
    }
    if (!strcmp(name, "free")) { guest_free(st, A(0)); return 0; }
    if (!strcmp(name, "realloc")) {
        uint32_t old = A(0), size = A(1);
        if (!old) { *result = guest_alloc(st, size); return 0; }
        uint32_t fresh = guest_alloc(st, size);
        if (fresh) {
            uint32_t old_size = guest_alloc_size(st, old);
            uint32_t n = old_size && old_size < size ? old_size : size;
            uint8_t *buf = malloc(n ? n : 1);
            if (buf) {
                guest_read(st, old, buf, n);
                guest_write(st, fresh, buf, n);
                free(buf);
            }
            guest_free(st, old);
        }
        *result = fresh;
        return 0;
    }
    if (!strcmp(name, "_initterm")) return 0; /* skipped, as reference */
    if (!strcmp(name, "__p__pctype")) { *result = st->pctype_ptr_addr; return 0; }
    if (!strcmp(name, "__p___mb_cur_max")) { *result = st->mbcur_addr; return 0; }
    if (!strcmp(name, "_isctype")) {
        uint32_t c = A(0), mask = A(1);
        *result = c < 256 ? (pctype_table[c + 1] & mask) : 0;
        return 0;
    }
    if (!strcmp(name, "toupper") || !strcmp(name, "tolower")) {
        int c = (int)A(0);
        int upper = name[0] == 't' && name[1] == 'o' && name[2] == 'u';
        if (c >= 0 && c < 256) {
            if (upper) {
                if (c >= 'a' && c <= 'z') c -= 32;
                else if (c >= 0xE0 && c <= 0xFE && c != 0xF7) c -= 32;
                else if (c == 0xFF) c = 376;  /* ÿ -> Ÿ (Python str.upper) */
                else if (c == 0xB5) c = 924;  /* µ -> Μ */
            } else {
                if (c >= 'A' && c <= 'Z') c += 32;
                else if (c >= 0xC0 && c <= 0xDE && c != 0xD7) c += 32;
            }
        }
        *result = (uint32_t)c;
        return 0;
    }
    if (!strcmp(name, "strncpy") || !strcmp(name, "strncat") ||
        !strcmp(name, "strncmp")) {
        uint32_t dst = A(0), src = A(1), n = A(2);
        if (n > 65536) n = 65536;
        char *s = malloc(n + 2), *d = malloc(4098);
        if (!s || !d) { free(s); free(d); return 0; }
        size_t slen = read_cstr(st, src, n + 1, s);
        if (!strcmp(name, "strncmp")) {
            size_t dlen = read_cstr(st, dst, n + 1, d);
            size_t a_len = dlen < n ? dlen : n;
            size_t b_len = slen < n ? slen : n;
            size_t min = a_len < b_len ? a_len : b_len;
            int cmp = min ? memcmp(d, s, min) : 0;
            if (!cmp) cmp = (a_len > b_len) - (a_len < b_len);
            *result = (uint32_t)cmp;
        } else if (!strcmp(name, "strncpy")) {
            size_t copy = slen < n ? slen : n;
            guest_write(st, dst, s, copy);
            if (n > copy) guest_zero(st, dst + (uint32_t)copy,
                                     n - (uint32_t)copy);
            *result = dst;
        } else { /* strncat */
            size_t dlen = read_cstr(st, dst, 4096, d);
            size_t copy = slen < n ? slen : n;
            guest_write(st, dst + (uint32_t)dlen, s, copy);
            uint8_t zero = 0;
            guest_write(st, dst + (uint32_t)(dlen + copy), &zero, 1);
            *result = dst;
        }
        free(s); free(d);
        return 0;
    }
    if (!strcmp(name, "strchr") || !strcmp(name, "strrchr") ||
        !strcmp(name, "strspn") || !strcmp(name, "strcspn")) {
        char *s = malloc(4098), *set = malloc(4098);
        if (!s || !set) { free(s); free(set); return 0; }
        size_t len = read_cstr(st, A(0), 4096, s);
        if (!strcmp(name, "strchr") || !strcmp(name, "strrchr")) {
            char ch = (char)(A(1) & 0xFF);
            const char *found = NULL;
            if (ch) {
                found = name[3] == 'c' ? strchr(s, ch) : strrchr(s, ch);
            }
            *result = found ? A(0) + (uint32_t)(found - s) : 0;
        } else {
            read_cstr(st, A(1), 4096, set);
            int want_in = !strcmp(name, "strspn");
            size_t i = 0;
            while (i < len && ((strchr(set, s[i]) != NULL) == want_in)) i++;
            *result = (uint32_t)i;
        }
        free(s); free(set);
        return 0;
    }
    if (!strcmp(name, "_ltoa")) {
        int32_t val = (int32_t)A(0);
        uint32_t radix = A(2);
        char buf[40];
        if (radix == 16) {
            /* Python format(val, 'x'): sign + magnitude. */
            if (val < 0) snprintf(buf, sizeof(buf), "-%x", (uint32_t)-val);
            else snprintf(buf, sizeof(buf), "%x", (uint32_t)val);
        } else {
            snprintf(buf, sizeof(buf), "%d", val);
        }
        guest_write(st, A(1), buf, strlen(buf) + 1);
        *result = A(1);
        return 0;
    }
    if (!strcmp(name, "time")) {
        if (A(0)) wr32(st, A(0), 1700000000u);
        *result = 1700000000u;
        return 0;
    }
    if (!strcmp(name, "localtime")) { *result = guest_alloc(st, 36); return 0; }
    if (!strcmp(name, "fopen")) {
        char path[1024];
        read_cstr(st, A(0), sizeof(path) - 1, path);
        const char *base = classic_basename(path);
        const char *real = NULL;
        if (classic_ieq(base, classic_basename(st->engine->base_path)))
            real = st->engine->base_path;
        else if (st->engine->language_path &&
                 classic_ieq(base,
                             classic_basename(st->engine->language_path)))
            real = st->engine->language_path;
        if (real) {
            FILE *f = fopen(real, "rb");
            if (f) {
                uint32_t handle = guest_alloc(st, 16);
                for (int i = 0; i < 16; i++) {
                    if (!st->files[i].file) {
                        st->files[i].handle = handle;
                        st->files[i].file = f;
                        break;
                    }
                }
                *result = handle;
                return 0;
            }
        }
        if (st->debug) fprintf(stderr, "  fopen miss %s\n", path);
        return 0;
    }
    if (!strcmp(name, "fread")) {
        uint32_t buf = A(0), size = A(1), count = A(2), handle = A(3);
        FILE *f = NULL;
        for (int i = 0; i < 16; i++)
            if (st->files[i].file && st->files[i].handle == handle)
                f = st->files[i].file;
        if (!f || size == 0) return 0;
        uint64_t want = (uint64_t)size * count;
        if (want > 16u * 1024 * 1024) want = 16u * 1024 * 1024;
        uint8_t *data = malloc((size_t)want);
        if (!data) return 0;
        size_t got = fread(data, 1, (size_t)want, f);
        guest_write(st, buf, data, got);
        free(data);
        *result = (uint32_t)(got / size);
        return 0;
    }
    if (!strcmp(name, "fclose")) {
        for (int i = 0; i < 16; i++) {
            if (st->files[i].file && st->files[i].handle == A(0)) {
                fclose(st->files[i].file);
                st->files[i].file = NULL;
                st->files[i].handle = 0;
            }
        }
        return 0;
    }

    /* --- KERNEL32 (stdcall) --- */
    if (!strcmp(name, "GetVersion")) { *result = 0x000A2805; return 0; }
    if (!strcmp(name, "GlobalAlloc") || !strcmp(name, "LocalAlloc")) {
        *result = guest_alloc(st, A(1));
        return 2;
    }
    if (!strcmp(name, "GlobalLock") || !strcmp(name, "LocalLock")) {
        *result = A(0);
        return 1;
    }
    if (!strcmp(name, "GlobalUnlock") || !strcmp(name, "LocalUnlock")) {
        *result = 1;
        return 1;
    }
    if (!strcmp(name, "GlobalFree") || !strcmp(name, "LocalFree")) {
        guest_free(st, A(0));
        return 1;
    }
    if (!strcmp(name, "LoadLibraryA")) {
        char path[1024];
        read_cstr(st, A(0), sizeof(path) - 1, path);
        char *lib = lower_dup(classic_basename(path));
        for (int i = 0; i < st->n_dlls && lib; i++) {
            if (!strcmp(lib, st->dlls[i].name_lower) ||
                !strcmp(lib, st->dlls[i].canonical_lower)) {
                *result = st->dlls[i].base;
                free(lib);
                return 1;
            }
        }
        if (st->debug) fprintf(stderr, "  LoadLibrary miss %s\n", path);
        snprintf(st->unhandled, sizeof(st->unhandled),
                 "LoadLibraryA('%s') not available", classic_basename(path));
        st->unhandled_count++;
        free(lib);
        return 1;
    }
    if (!strcmp(name, "GetProcAddress")) {
        uint32_t h = A(0), fn = A(1);
        for (int i = 0; i < st->n_dlls; i++) {
            if (st->dlls[i].base != h) continue;
            if (fn < 0x10000) { /* ordinal */
                for (int j = 0; j < st->dlls[i].n_exports; j++)
                    if (st->dlls[i].exports[j].ordinal == fn)
                        *result = st->dlls[i].exports[j].addr;
            } else {
                char fname[128];
                read_cstr(st, fn, sizeof(fname) - 1, fname);
                for (int j = 0; j < st->dlls[i].n_exports; j++)
                    if (st->dlls[i].exports[j].name &&
                        !strcmp(st->dlls[i].exports[j].name, fname))
                        *result = st->dlls[i].exports[j].addr;
                if (!*result && st->debug)
                    fprintf(stderr, "  GetProcAddress miss %s\n", fname);
            }
        }
        return 2;
    }
    if (!strcmp(name, "FreeLibrary")) { *result = 1; return 1; }

    /* --- USER32 --- */
    if (!strcmp(name, "RegisterClassA")) {
        st->wndproc = rd32(st, A(0) + 4);
        *result = 0xC000;
        return 1;
    }
    if (!strcmp(name, "CreateWindowExA")) { *result = 0x10001; return 12; }
    if (!strcmp(name, "DestroyWindow")) { *result = 1; return 1; }
    if (!strcmp(name, "RegisterWindowMessageA")) {
        st->sync_msg = 0xC100;
        *result = st->sync_msg;
        return 1;
    }
    if (!strcmp(name, "PostMessageA")) {
        queue_message(st, A(0), A(1), A(2), A(3));
        *result = 1;
        return 4;
    }
    if (!strcmp(name, "PeekMessageA")) return 5; /* host delivers directly */
    if (!strcmp(name, "TranslateMessage")) return 1;
    if (!strcmp(name, "DispatchMessageA")) return 1;
    if (!strcmp(name, "DefWindowProcA")) return 4;

    /* --- WINMM --- */
    if (!strcmp(name, "waveOutGetNumDevs")) { *result = 1; return 0; }
    if (!strcmp(name, "waveOutOpen")) {
        if (++st->wo_count > 6) {
            snprintf(st->unhandled, sizeof(st->unhandled),
                     "waveOutOpen loop guard tripped");
            st->unhandled_count++;
            st->stop = STOP_GUARD;
            uc_emu_stop(st->uc);
            return 6;
        }
        uint32_t phwo = A(0), fmt = A(2), cb = A(3), flags = A(5);
        uint8_t wf[18];
        if (guest_read(st, fmt, wf, sizeof(wf))) {
            st->wave_channels = pe_u16(wf + 2);
            st->wave_rate = (int)pe_u32(wf + 4);
            st->wave_bits = pe_u16(wf + 14);
        }
        if (flags & 0x10000) st->cb_wnd = cb; /* CALLBACK_WINDOW */
        if (phwo) wr32(st, phwo, 0x20001);
        if (st->debug)
            fprintf(stderr, "  waveOutOpen rate=%d bits=%d ch=%d\n",
                    st->wave_rate, st->wave_bits, st->wave_channels);
        return 6;
    }
    if (!strcmp(name, "waveOutPrepareHeader") ||
        !strcmp(name, "waveOutUnprepareHeader"))
        return 3;
    if (!strcmp(name, "waveOutWrite")) {
        uint32_t hdr = A(1);
        uint32_t lpdata = rd32(st, hdr);
        uint32_t buflen = rd32(st, hdr + 4);
        uint32_t recorded = rd32(st, hdr + 8);
        if (st->debug)
            fprintf(stderr, "  waveOutWrite buflen=%u recorded=%u\n",
                    buflen, recorded);
        if (recorded > 0 && recorded < buflen) buflen = recorded;
        if (lpdata && buflen) {
            if (buflen > 1024 * 1024) buflen = 1024 * 1024;
            uint8_t *data = malloc(buflen);
            if (data) {
                if (guest_read(st, lpdata, data, buflen))
                    capture_pcm(st, data, buflen);
                free(data);
            }
        }
        wr32(st, hdr + 16, rd32(st, hdr + 16) | 1); /* WHDR_DONE */
        if (st->cb_wnd)
            queue_message(st, st->cb_wnd, 0x3BD, A(0), hdr); /* MM_WOM_DONE */
        if (classic_cancelled(st->engine)) {
            st->stop = STOP_CANCEL;
            uc_emu_stop(st->uc);
        }
        return 3;
    }
    if (!strcmp(name, "waveOutClose") || !strcmp(name, "waveOutPause") ||
        !strcmp(name, "waveOutRestart") || !strcmp(name, "waveOutReset"))
        return 1;
    if (!strcmp(name, "timeGetTime")) {
        st->vtime += 5;
        *result = st->vtime;
        return 0;
    }
    if (!strcmp(name, "timeBeginPeriod") || !strcmp(name, "timeEndPeriod"))
        return 1;
    if (!strcmp(name, "timeSetEvent")) {
        uint32_t tid = 0x30001 + (uint32_t)st->n_timers;
        sv_timer t = {tid, A(2), A(3), A(0), A(4)};
        int replaced = 0;
        for (int i = 0; i < st->n_timers; i++)
            if (st->timers[i].id == tid) { st->timers[i] = t; replaced = 1; }
        if (!replaced) {
            if (st->n_timers == st->cap_timers) {
                int ncap = st->cap_timers ? st->cap_timers * 2 : 16;
                sv_timer *grown =
                    realloc(st->timers, (size_t)ncap * sizeof(sv_timer));
                if (!grown) return 5;
                st->timers = grown;
                st->cap_timers = ncap;
            }
            st->timers[st->n_timers++] = t;
        }
        *result = tid;
        return 5;
    }
    if (!strcmp(name, "timeKillEvent")) {
        for (int i = 0; i < st->n_timers; i++) {
            if (st->timers[i].id == A(0)) {
                memmove(&st->timers[i], &st->timers[i + 1],
                        (size_t)(st->n_timers - i - 1) * sizeof(sv_timer));
                st->n_timers--;
                break;
            }
        }
        return 1;
    }

    /* Unhandled import: the reference harness logs and returns 0.
     * Record it loudly (surfaced in last_error) and do the same. */
    fprintf(stderr, "UNHANDLED import %s!%s\n", dll, name);
    snprintf(st->unhandled, sizeof(st->unhandled),
             "unhandled import %s!%s", dll, name);
    st->unhandled_count++;
    return 0;
}

#undef A

static void hook_code(uc_engine *uc, uint64_t address, uint32_t size,
                      void *user) {
    (void)size;
    sv_state *st = user;
    if (address < STUB_ADDR ||
        address >= STUB_ADDR + (uint64_t)st->n_stubs * 16 ||
        ((address - STUB_ADDR) & 15) != 0) {
        snprintf(st->unhandled, sizeof(st->unhandled),
                 "guest jumped into stub area at 0x%llx",
                 (unsigned long long)address);
        st->unhandled_count++;
        st->stop = STOP_GUARD;
        uc_emu_stop(uc);
        return;
    }
    if (classic_cancelled(st->engine)) {
        st->stop = STOP_CANCEL;
        uc_emu_stop(uc);
        return;
    }
    int idx = (int)((address - STUB_ADDR) / 16);
    uint32_t esp = 0;
    uc_reg_read(uc, UC_X86_REG_ESP, &esp);
    uint32_t ret = rd32(st, esp);
    uint32_t result = 0;
    int nargs = handle_import(st, st->stubs[idx].dll, st->stubs[idx].name,
                              esp + 4, &result);
    uint32_t v = result;
    uc_reg_write(uc, UC_X86_REG_EAX, &v);
    v = esp + 4 + 4u * (uint32_t)nargs;
    uc_reg_write(uc, UC_X86_REG_ESP, &v);
    v = ret;
    uc_reg_write(uc, UC_X86_REG_EIP, &v);
}

static void hook_block(uc_engine *uc, uint64_t address, uint32_t size,
                       void *user) {
    (void)address; (void)size;
    sv_state *st = user;
    if (++st->block_counter % 8192) return;
    if (classic_cancelled(st->engine)) {
        st->stop = STOP_CANCEL;
        uc_emu_stop(uc);
    } else if (st->deadline && classic_now() > st->deadline) {
        st->stop = STOP_TIMEOUT;
        uc_emu_stop(uc);
    }
}

/* ---------------- guest build / teardown ---------------- */

static void teardown_guest(sv_state *st) {
    if (st->uc) { uc_close(st->uc); st->uc = NULL; }
    for (int i = 0; i < st->n_dlls; i++) {
        free(st->dlls[i].name_lower);
        free(st->dlls[i].canonical_lower);
        for (int j = 0; j < st->dlls[i].n_exports; j++)
            free(st->dlls[i].exports[j].name);
        free(st->dlls[i].exports);
    }
    st->n_dlls = 0;
    st->base_dll = st->lang_dll = NULL;
    st->n_allocs = st->n_free = st->n_stubs = 0;
    st->msg_head = st->msg_count = 0;
    st->n_timers = 0;
    for (int i = 0; i < 16; i++) {
        if (st->files[i].file) fclose(st->files[i].file);
        st->files[i].file = NULL;
        st->files[i].handle = 0;
    }
    st->built = 0;
    st->dirty = 0;
    st->guest_fresh = 0;
    st->handle = 0;
    st->cb_wnd = st->wndproc = st->sync_msg = 0;
}

static classic_status build_guest(classic_engine *engine, sv_state *st) {
    teardown_guest(st);
    st->deadline = classic_now() + LOAD_DEADLINE_S;
    st->vtime = 1000;
    st->wo_count = 0;
    st->gain = 1.0;
    st->hold_len = 0;
    st->captured_total = 0;
    st->wave_rate = 11025;
    st->wave_bits = 8;
    st->wave_channels = 1;
    st->unhandled[0] = 0;
    st->unhandled_count = 0;
    st->block_counter = 0;

    uc_err err = uc_open(UC_ARCH_X86, UC_MODE_32, &st->uc);
    if (err != UC_ERR_OK) {
        st->deadline = 0;
        return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                            "SoftVoice: uc_open failed: %s",
                            uc_strerror(err));
    }
    static const struct { uint32_t addr, size; } regions[] = {
        {STACK_ADDR, STACK_SZ}, {HEAP_ADDR, HEAP_SZ},
        {STUB_ADDR, STUB_SZ},   {SENTINEL, 0x1000},
        {DATA_ADDR, DATA_SZ},
    };
    for (size_t i = 0; i < sizeof(regions) / sizeof(regions[0]); i++) {
        err = uc_mem_map(st->uc, regions[i].addr, regions[i].size,
                         UC_PROT_ALL);
        if (err != UC_ERR_OK) {
            st->deadline = 0;
            teardown_guest(st);
            return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                                "SoftVoice: guest memory map failed: %s",
                                uc_strerror(err));
        }
    }
    uint8_t ret = 0xC3;
    guest_write(st, SENTINEL, &ret, 1);
    st->heap_ptr = HEAP_ADDR + 0x1000;
    st->data_ptr = DATA_ADDR + 0x1000;
    st->pctype_addr = DATA_ADDR + 0x800;
    guest_write(st, st->pctype_addr, pctype_table, sizeof(pctype_table));
    st->pctype_ptr_addr = DATA_ADDR + 0x400;
    wr32(st, st->pctype_ptr_addr, st->pctype_addr + 2);
    st->mbcur_addr = DATA_ADDR + 0x404;
    wr32(st, st->mbcur_addr, 1);
    uc_hook hook;
    err = uc_hook_add(st->uc, &hook, UC_HOOK_CODE, (void *)hook_code, st,
                      STUB_ADDR, STUB_ADDR + STUB_SZ - 1);
    if (err == UC_ERR_OK)
        err = uc_hook_add(st->uc, &hook, UC_HOOK_BLOCK,
                          (void *)hook_block, st, 1, 0);
    if (err != UC_ERR_OK) {
        st->deadline = 0;
        teardown_guest(st);
        return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                            "SoftVoice: hook setup failed: %s",
                            uc_strerror(err));
    }

    /* Reference order: language DLL first, then base DLL (stub and
     * heap allocation order follow from this). */
    const char *canonical =
        strcmp(st->language, "es") == 0 ? "tispan32.dll" : "tieng32.dll";
    st->lang_dll = load_dll(engine, st, engine->language_path, canonical,
                            st->lang_data, st->lang_size);
    if (!st->lang_dll) {
        classic_status s = st->load_status ? st->load_status
                                           : CLASSIC_ERR_FILE_INVALID;
        st->deadline = 0; teardown_guest(st); return s;
    }
    st->base_dll = load_dll(engine, st, engine->base_path, "tibase32.dll",
                            st->base_data, st->base_size);
    if (!st->base_dll) {
        classic_status s = st->load_status ? st->load_status
                                           : CLASSIC_ERR_FILE_INVALID;
        st->deadline = 0; teardown_guest(st); return s;
    }

    uc_err fault;
    uint32_t args[3];
    args[0] = st->lang_dll->base; args[1] = 1; args[2] = 0;
    call_result r = guest_call(st, st->lang_dll->entry, args, 3, NULL,
                               &fault);
    if (r != CALL_OK) {
        st->deadline = 0;
        classic_status s = call_status(engine, st, r, fault,
                                       "language DLL DllMain");
        teardown_guest(st);
        return s;
    }
    args[0] = st->base_dll->base;
    r = guest_call(st, st->base_dll->entry, args, 3, NULL, &fault);
    if (r != CALL_OK) {
        st->deadline = 0;
        classic_status s = call_status(engine, st, r, fault, "DllMain");
        teardown_guest(st);
        return s;
    }

    uint32_t open_fn = find_export(st->base_dll, "_SVOpenSpeech@20",
                                   "SVOpenSpeech");
    if (!open_fn) {
        st->deadline = 0;
        teardown_guest(st);
        return classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                            "SoftVoice: '%s' has no SVOpenSpeech export; "
                            "is it really tibase32.dll?",
                            classic_basename(engine->base_path));
    }
    uint32_t out = guest_alloc(st, 4);
    uint32_t flags = (strcmp(st->language, "es") == 0 ? 0x2u : 0x1u) |
                     0x00400000u /* 8-bit */ | 0x04000000u /* 11025 Hz */;
    uint32_t open_args[5] = {out, 0, 0, flags, 0};
    uint32_t rc = 0;
    r = guest_call(st, open_fn, open_args, 5, &rc, &fault);
    if (r != CALL_OK) {
        st->deadline = 0;
        classic_status s = call_status(engine, st, r, fault, "SVOpenSpeech");
        teardown_guest(st);
        return s;
    }
    st->handle = rd32(st, out);
    if (rc != 0 || !st->handle) {
        char detail[256] = "";
        uint32_t err_fn = find_export(st->base_dll, "_SVGetErrorText@12",
                                      "SVGetErrorText");
        if (err_fn) {
            uint32_t errbuf = guest_alloc(st, 256);
            uint32_t eargs[3] = {rc, errbuf, 255};
            if (guest_call(st, err_fn, eargs, 3, NULL, &fault) == CALL_OK)
                read_cstr(st, errbuf, sizeof(detail) - 1, detail);
        }
        st->deadline = 0;
        teardown_guest(st);
        return classic_fail(engine, CLASSIC_ERR_ENGINE_ERROR,
                            "SoftVoice: SVOpenSpeech failed (rc=%u)%s%s",
                            rc, detail[0] ? ": " : "", detail);
    }
    classic_status status = pump(engine, st, 200);
    st->deadline = 0;
    if (status != CLASSIC_OK) {
        teardown_guest(st);
        return status;
    }
    st->built = 1;
    st->dirty = 0;
    st->guest_fresh = 1;
    return CLASSIC_OK;
}

/* ---------------- public (internal) entry points ---------------- */

classic_status sv_load(classic_engine *engine) {
    sv_destroy(engine);
    sv_state *st = calloc(1, sizeof(*st));
    if (!st)
        return classic_fail(engine, CLASSIC_ERR_NO_MEMORY,
                            "SoftVoice: out of memory");
    st->engine = engine;
    const char *dbg = getenv("CLASSIC_DEBUG");
    st->debug = dbg && dbg[0] == '1';
    /* Language from the file name: tispan32.dll is Spanish. */
    char *lower = lower_dup(classic_basename(engine->language_path));
    snprintf(st->language, sizeof(st->language), "%s",
             lower && strstr(lower, "span") ? "es" : "en");
    free(lower);
    classic_status read_status;
    st->lang_data = classic_read_file(engine, engine->language_path,
                                      MAX_DLL_SIZE, &st->lang_size,
                                      &read_status);
    if (!st->lang_data) { free(st); return read_status; }
    st->base_data = classic_read_file(engine, engine->base_path,
                                      MAX_DLL_SIZE, &st->base_size,
                                      &read_status);
    if (!st->base_data) {
        free(st->lang_data);
        free(st);
        return read_status;
    }
    engine->impl = st;
    classic_status status = build_guest(engine, st);
    if (status != CLASSIC_OK) {
        /* Keep the state (paths/language) so a retry can rebuild, but
         * classic_load reports the failure and marks not-loaded. */
        st->built = 0;
    }
    return status;
}

classic_status sv_synthesise(classic_engine *engine, const uint8_t *text,
                             size_t text_len,
                             const classic_params *params) {
    sv_state *st = engine->impl;
    if (!st)
        return classic_fail(engine, CLASSIC_ERR_NOT_LOADED,
                            "SoftVoice: no DLLs loaded");
    if (params->personality_id < 0 || params->personality_id > 19)
        return classic_fail(engine, CLASSIC_ERR_BAD_ARGUMENT,
                            "SoftVoice: personality %d out of range 0..19",
                            params->personality_id);
    if (params->language && strcmp(params->language, st->language) != 0)
        return classic_fail(engine, CLASSIC_ERR_NOT_LOADED,
                            "SoftVoice: language '%s' requested but '%s' "
                            "DLL is loaded; call classic_load to switch",
                            params->language, st->language);
    if (text_len > MAX_TEXT)
        return classic_fail(engine, CLASSIC_ERR_BAD_ARGUMENT,
                            "SoftVoice: chunk of %zu chars exceeds the "
                            "%d-char harness limit; chunk the text first",
                            text_len, MAX_TEXT);
    if (text_len == 0) return CLASSIC_OK;
    if (!st->built || st->dirty || !st->guest_fresh) {
        classic_status status = build_guest(engine, st);
        if (status != CLASSIC_OK) return status;
    }
    st->guest_fresh = 0; /* one utterance per guest, as the reference */

    st->deadline = classic_now() + SYNTH_DEADLINE_S;
    st->hold_len = 0;
    st->captured_total = 0;
    st->data_ptr = DATA_ADDR + 0x1000;
    st->gain = isnan(params->volume) ? 1.0
               : params->volume < 0 ? 0.0 : params->volume;
    uc_err fault;
    uint32_t rc = 0;
    uint32_t pers_fn = find_export(st->base_dll, "_SVSetPersonality@8",
                                   "SVSetPersonality");
    uint32_t tts_fn = find_export(st->base_dll, "_SVTTS@32", "SVTTS");
    if (!pers_fn || !tts_fn) {
        st->deadline = 0;
        return classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                            "SoftVoice: missing SVSetPersonality/SVTTS "
                            "exports");
    }
    uint32_t args2[2] = {st->handle, (uint32_t)params->personality_id};
    call_result r = guest_call(st, pers_fn, args2, 2, &rc, &fault);
    if (r != CALL_OK) {
        st->deadline = 0;
        return call_status(engine, st, r, fault, "SVSetPersonality");
    }
    if (rc != 0) {
        st->deadline = 0;
        return classic_fail(engine, CLASSIC_ERR_ENGINE_ERROR,
                            "SoftVoice: SVSetPersonality(%d) failed rc=%u",
                            params->personality_id, rc);
    }
    /* Rate/pitch after personality (presets reset parameters). A
     * multiplier of exactly 1.0 leaves the preset alone. */
    struct { int native_flag; int native_value; double multiplier;
             double scale; int lo, hi; const char *decorated;
             const char *plain; const char *what; } setters[2] = {
        {CLASSIC_NATIVE_RATE, params->native_rate,
         params->rate_multiplier, 150.0, 20, 500,
         "_SVSetRate@8", "SVSetRate", "SVSetRate"},
        {CLASSIC_NATIVE_PITCH, params->native_pitch,
         params->pitch_multiplier, 100.0, 10, 400,
         "_SVSetPitch@8", "SVSetPitch", "SVSetPitch"},
    };
    for (int i = 0; i < 2; i++) {
        int value;
        if (params->native_flags & setters[i].native_flag) {
            value = setters[i].native_value;
        } else if (setters[i].multiplier == 1.0 ||
                   !(setters[i].multiplier > 0) ||
                   isnan(setters[i].multiplier)) {
            continue;
        } else {
            value = (int)lrint(setters[i].scale * setters[i].multiplier);
        }
        if (value < setters[i].lo) value = setters[i].lo;
        if (value > setters[i].hi) value = setters[i].hi;
        uint32_t fn = find_export(st->base_dll, setters[i].decorated,
                                  setters[i].plain);
        if (!fn) {
            st->deadline = 0;
            return classic_fail(engine, CLASSIC_ERR_ENGINE_ERROR,
                                "SoftVoice: %s export missing",
                                setters[i].what);
        }
        uint32_t sargs[2] = {st->handle, (uint32_t)value};
        r = guest_call(st, fn, sargs, 2, &rc, &fault);
        if (r != CALL_OK) {
            st->deadline = 0;
            return call_status(engine, st, r, fault, setters[i].what);
        }
        if (rc != 0) {
            st->deadline = 0;
            return classic_fail(engine, CLASSIC_ERR_ENGINE_ERROR,
                                "SoftVoice: %s(%d) failed rc=%u",
                                setters[i].what, value, rc);
        }
    }

    uint32_t txt = write_cstr(st, text, text_len);
    uint32_t targs[8] = {st->handle, txt, 0, 0, 0, 0, 0, 0};
    r = guest_call(st, tts_fn, targs, 8, &rc, &fault);
    if (r != CALL_OK) {
        st->deadline = 0;
        return call_status(engine, st, r, fault, "SVTTS");
    }
    if (rc != 0) {
        st->deadline = 0;
        st->dirty = 1;
        return classic_fail(engine, CLASSIC_ERR_ENGINE_ERROR,
                            "SoftVoice: SVTTS failed rc=%u", rc);
    }
    /* Pump messages/timers until the engine goes quiet (reference:
     * 60 rounds of pump(50), stopping when no new PCM and no queued
     * messages). Keep going past 60 while PCM is still arriving --
     * long chunks need it -- bounded by the watchdog deadline. */
    classic_status status = CLASSIC_OK;
    for (int i = 0;; i++) {
        uint64_t before = st->captured_total;
        status = pump(engine, st, 50);
        if (status != CLASSIC_OK) break;
        if (st->captured_total == before && st->msg_count == 0) break;
        if (i >= 60 && st->captured_total == before) {
            status = classic_fail(engine, CLASSIC_ERR_TIMEOUT,
                                  "SoftVoice: engine did not go quiet "
                                  "(%d messages still queued)",
                                  st->msg_count);
            st->dirty = 1;
            break;
        }
        if (classic_now() > st->deadline) {
            status = classic_fail(engine, CLASSIC_ERR_TIMEOUT,
                                  "SoftVoice: synthesis exceeded %.0f s "
                                  "watchdog", SYNTH_DEADLINE_S);
            st->dirty = 1;
            break;
        }
    }
    st->deadline = 0;
    st->hold_len = 0; /* drop trailing silence padding */
    if (status != CLASSIC_OK) return status;
    if (st->captured_total == 0) {
        st->dirty = 1;
        return classic_fail(engine, CLASSIC_ERR_ENGINE_ERROR,
                            "SoftVoice: engine produced no audio");
    }
    if (st->unhandled_count > 0)
        classic_warn(engine, "SoftVoice: %s (synthesis still produced "
                             "audio)", st->unhandled);
    return CLASSIC_OK;
}

void sv_destroy(classic_engine *engine) {
    sv_state *st = engine->impl;
    if (!st) return;
    engine->impl = NULL;
    teardown_guest(st);
    free(st->base_data);
    free(st->lang_data);
    free(st->allocs);
    free(st->free_list);
    free(st->stubs);
    free(st->messages);
    free(st->timers);
    free(st->hold);
    free(st->scratch);
    free(st);
}
