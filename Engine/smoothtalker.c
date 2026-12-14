/*
 * Classic TTS engine harness: SmoothTalker (First Byte, Dr. Sbaitso voice).
 *
 * Port of the Python reference harness smoothtalker_linux.py, which adapted
 * the emulation harness from Josh Kennedy's SmoothTalker / Dr. Sbaitso NVDA
 * add-on (add-on code MIT; Unicorn GPL-2.0). The engine image is the user's
 * own file (a DOS conventional-memory snapshot with the SBTALKER TSR
 * resident, "SBR1" header + image), loaded at run time from the path given
 * to classic_load. It is never bundled, copied or uploaded by this code;
 * the app ships empty.
 *
 * How it works (identical to the reference harness):
 *   - Unicorn x86, UC_MODE_16 (real mode). Guest RAM 0x110000 bytes at
 *     linear 0; the engine image is written verbatim at 0 so every far
 *     pointer inside it stays valid. No DOS / DOSBox.
 *   - Header (16 bytes): magic "SBR1", then res_seg, res_bx, ent_off,
 *     ent_seg, psp, flags (bit0 = SBTALKER resident). Text buffer =
 *     res_seg:res_bx+0x20; buffer[0] = length byte, text at buffer+1
 *     (CP437). Max 255 chars per call (structural).
 *   - Call convention: SS:SP = 0x4000:0xFFF0, DS=ES=res_seg,
 *     SI=DI=buffer offset, BX=res_bx, AX=function (7 = speak,
 *     2 = apply params), CS:IP = entry, far return = sentinel 0x5FFF:0.
 *   - Settings block at buffer+0x200, five words:
 *     (gender, tone, volume, pitch, speed); tone 0/1, others 0..9,
 *     default 5. Applied via an AL=2 call before every utterance.
 *   - Sound Blaster base 0x220, IRQ 7: IN/OUT hooks emulate the DSP
 *     (reset -> 0xAA, status, commands 0x40 time constant, 0x14/0x1C DMA
 *     output, 0x48 block size, 0xE1 version 2.1) and 8237 DMA channel 1.
 *     When a DMA block is armed, emulation stops, the block is copied
 *     out and streamed to the PCM callback, then IRQ7 is delivered
 *     through IVT vector 0x0F.
 *   - INT hooks: INT 21h AH=35/25/30/2A/2C, INT 16h (never a key),
 *     INT 1Ah AH=00 tick count; a block hook advances the fake BIOS tick
 *     (0x46C) every 2000 blocks and polls cancellation/deadline.
 *   - Output: 8-bit unsigned mono at the DSP rate (8475 Hz), converted
 *     to 16-bit signed. (The reference WAV writer resampled to 22050 Hz;
 *     this harness streams the native rate and lets the caller resample.)
 *   - The emulator is built once and reused (the engine is a TSR); after
 *     any non-clean exit (cancel/stall/fault/silence-end) it is rebuilt
 *     from the pristine image before the next utterance.
 *
 * Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "classic_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <unicorn/unicorn.h>
#include <unicorn/x86.h>

#define MEM_SIZE     0x110000 /* 1 MB + 64 KB guest RAM at linear 0 */
#define DUMP_HDR     16       /* "SBR1" + 6 words */
#define STACK_SEG    0x4000
#define STACK_TOP    0xFFF0
#define SENTINEL_SEG 0x5FFF
#define SENTINEL     (SENTINEL_SEG * 16)
#define FN_INIT      0x02     /* AL=2: apply parameter block */
#define FN_SPEAK     0x07     /* AL=7: speak buffer */
#define MAX_TEXT     255
#define PARAM_OFF    0x200
#define SB_BASE      0x220
#define SB_IRQ       7
#define MAX_INSNS    50000000 /* per emu_start segment, as reference */
#define MAX_BLOCKS   4096     /* DMA blocks per call, as reference */
#define SILENCE_LIMIT 16
#define MAX_IMAGE    (MEM_SIZE + DUMP_HDR)
/* Watchdog: generous wall-clock budget per synthesis. The reference
 * harness bounds work by MAX_INSNS per segment and MAX_BLOCKS; this is
 * the extra guard for a guest that spins without arming DMA (the block
 * hook polls it). 90 s is far above any legitimate chunk even under an
 * interpreter; cancellation is the responsive path. */
#define SYNTH_DEADLINE_S 90.0

typedef struct {
    /* Sound Blaster state, reset for every guest call (apply/speak). */
    uint8_t readfifo[8];
    int readfifo_len;
    uint8_t pending[3];
    int pending_len;
    int time_constant; /* -1 = unset */
    uint32_t dma_addr;
    uint32_t dma_page;
    uint32_t dma_count;
    int flipflop;
    int blocks;
    int irq_pending;
    int has_pending_dma;
    uint32_t pending_phys;
    uint32_t pending_length;
    int silent_run;
    int finished;
} sb_state;

typedef struct {
    uint8_t *image;      /* pristine engine image (after the header) */
    size_t image_size;
    uint16_t res_seg, res_bx, ent_off, ent_seg;
    uint16_t buf_off;
    uc_engine *uc;       /* NULL when not built / discarded */
    int dirty;           /* rebuild before next use */
    int just_rebuilt;
    int params_set;
    uint16_t params[5];  /* gender, tone, volume, pitch, speed */
    /* Per-call state (hooks). */
    sb_state sb;
    uint32_t ticks;
    uint64_t block_hook_count;
    int cancelled;
    int timed_out;
    double deadline;     /* classic_now() limit; 0 = none */
    double gain;         /* digital gain for emitted PCM (0 or 1) */
    classic_engine *engine;
    int16_t *scratch;    /* conversion buffer, grown as needed */
    size_t scratch_cap;
} st_state;

static int sb_sample_rate(const sb_state *sb) {
    if (sb->time_constant < 0) return 0;
    return (int)lrint(1000000.0 / (256 - sb->time_constant));
}

static void sb_reset(sb_state *sb) {
    memset(sb, 0, sizeof(*sb));
    sb->time_constant = -1;
}

/* ---------------- Sound Blaster DSP / DMA ---------------- */

static uint32_t sb_read(st_state *st, uint32_t port) {
    sb_state *sb = &st->sb;
    if (port == SB_BASE + 0x0C) return 0x00; /* write buffer ready */
    if (port == SB_BASE + 0x0E) return sb->readfifo_len ? 0x80 : 0x00;
    if (port == SB_BASE + 0x0A) {
        if (!sb->readfifo_len) return 0xFF;
        uint8_t v = sb->readfifo[0];
        memmove(sb->readfifo, sb->readfifo + 1, --sb->readfifo_len);
        return v;
    }
    return 0xFF;
}

static void sb_arm(st_state *st, uint32_t length) {
    sb_state *sb = &st->sb;
    sb->pending_phys = (sb->dma_page << 16) | sb->dma_addr;
    sb->pending_length = length;
    sb->has_pending_dma = 1;
    sb->irq_pending = 1;
    uc_emu_stop(st->uc); /* hand block to host, then IRQ */
}

static void sb_dsp(st_state *st, uint8_t v) {
    sb_state *sb = &st->sb;
    if (sb->pending_len) {
        sb->pending[sb->pending_len++] = v;
        uint8_t cmd = sb->pending[0];
        if (cmd == 0x40 && sb->pending_len == 2) {
            sb->time_constant = sb->pending[1];
            sb->pending_len = 0;
        } else if ((cmd == 0x14 || cmd == 0x1C || cmd == 0x48) &&
                   sb->pending_len == 3) {
            uint32_t length =
                ((uint32_t)sb->pending[2] << 8 | sb->pending[1]) + 1;
            sb->pending_len = 0;
            if (cmd != 0x48) sb_arm(st, length);
        }
        return;
    }
    if (v == 0x40 || v == 0x14 || v == 0x1C || v == 0x48) {
        sb->pending[0] = v;
        sb->pending_len = 1;
    } else if (v == 0xE1) { /* DSP version query -> 2.1 */
        sb->readfifo[sb->readfifo_len++] = 2;
        sb->readfifo[sb->readfifo_len++] = 1;
    }
}

static void sb_write(st_state *st, uint32_t port, uint32_t value) {
    sb_state *sb = &st->sb;
    uint8_t v = (uint8_t)(value & 0xFF);
    if (port == SB_BASE + 0x06) { /* DSP reset */
        if (v & 1) {
            sb->readfifo_len = 0;
            sb->pending_len = 0;
        } else {
            sb->readfifo[sb->readfifo_len++] = 0xAA;
        }
    } else if (port == SB_BASE + 0x0C) {
        sb_dsp(st, v);
    } else if (port == 0x02) { /* DMA ch1 address */
        sb->dma_addr = !sb->flipflop ? ((sb->dma_addr & 0xFF00) | v)
                                     : ((sb->dma_addr & 0x00FF) | (v << 8));
        sb->flipflop ^= 1;
    } else if (port == 0x03) { /* DMA ch1 count */
        sb->dma_count = !sb->flipflop ? ((sb->dma_count & 0xFF00) | v)
                                      : ((sb->dma_count & 0x00FF) | (v << 8));
        sb->flipflop ^= 1;
    } else if (port == 0x0C) { /* clear flip-flop */
        sb->flipflop = 0;
    } else if (port == 0x81 || port == 0x82 || port == 0x83 ||
               port == 0x87) { /* DMA page registers */
        sb->dma_page = v;
    }
}

/* Copy the armed DMA block out of guest RAM and stream it. Returns
 * non-zero if the PCM callback asked to abort. */
static int sb_commit(st_state *st) {
    sb_state *sb = &st->sb;
    if (!sb->has_pending_dma) return 0;
    uint32_t phys = sb->pending_phys;
    uint32_t length = sb->pending_length;
    sb->has_pending_dma = 0;
    if (phys >= MEM_SIZE) length = 0;
    else if (length > MEM_SIZE - phys) length = MEM_SIZE - phys;
    uint8_t *data = malloc(length ? length : 1);
    if (!data) { sb->finished = 1; return 0; }
    if (length) uc_mem_read(st->uc, phys, data, length);
    sb->blocks++;
    int rate = sb_sample_rate(sb);
    int aborted = 0;
    if (length) {
        if (st->scratch_cap < length) {
            int16_t *grown = realloc(st->scratch, length * sizeof(int16_t));
            if (grown) { st->scratch = grown; st->scratch_cap = length; }
        }
        if (st->scratch_cap >= length)
            aborted = classic_emit_u8(st->engine, data, length,
                                      rate ? rate : 11025, st->gain,
                                      st->scratch);
    }
    if (length) {
        uint8_t lo = 0xFF, hi = 0x00;
        for (uint32_t i = 0; i < length; i++) {
            if (data[i] < lo) lo = data[i];
            if (data[i] > hi) hi = data[i];
        }
        if ((int)hi - (int)lo < 4) {
            if (++sb->silent_run >= SILENCE_LIMIT) sb->finished = 1;
        } else {
            sb->silent_run = 0;
        }
    }
    free(data);
    return aborted;
}

/* ---------------- Unicorn hooks ---------------- */

static uint32_t hook_in(uc_engine *uc, uint32_t port, int size, void *user) {
    (void)uc; (void)size;
    return sb_read((st_state *)user, port);
}

static void hook_out(uc_engine *uc, uint32_t port, int size, uint32_t value,
                     void *user) {
    (void)uc; (void)size;
    sb_write((st_state *)user, port, value);
}

static uint16_t reg16(uc_engine *uc, int reg) {
    uint32_t v = 0;
    uc_reg_read(uc, reg, &v);
    return (uint16_t)v;
}

static void hook_intr(uc_engine *uc, uint32_t intno, void *user) {
    st_state *st = user;
    uint16_t ax = reg16(uc, UC_X86_REG_AX);
    uint8_t ah = (uint8_t)(ax >> 8), al = (uint8_t)ax;
    if (intno == 0x21) {
        if (ah == 0x35) { /* get interrupt vector */
            uint8_t vec[4];
            uc_mem_read(uc, al * 4, vec, 4);
            uint16_t off = (uint16_t)(vec[0] | vec[1] << 8);
            uint16_t seg = (uint16_t)(vec[2] | vec[3] << 8);
            uint32_t v = seg; uc_reg_write(uc, UC_X86_REG_ES, &v);
            v = off; uc_reg_write(uc, UC_X86_REG_BX, &v);
        } else if (ah == 0x25) { /* set interrupt vector */
            uint16_t ds = reg16(uc, UC_X86_REG_DS);
            uint16_t dx = reg16(uc, UC_X86_REG_DX);
            uint8_t vec[4] = {(uint8_t)dx, (uint8_t)(dx >> 8),
                              (uint8_t)ds, (uint8_t)(ds >> 8)};
            uc_mem_write(uc, al * 4, vec, 4);
        } else if (ah == 0x30) { /* DOS version */
            uint32_t v = 0x0005; uc_reg_write(uc, UC_X86_REG_AX, &v);
        } else if (ah == 0x2A || ah == 0x2C) { /* date / time */
            uint32_t v = 0;
            uc_reg_write(uc, UC_X86_REG_CX, &v);
            uc_reg_write(uc, UC_X86_REG_DX, &v);
        }
        uint32_t flags = 0;
        uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags);
        flags &= ~0x01u; /* clear carry */
        uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags);
    } else if (intno == 0x16) { /* keyboard: never a key */
        if (ah == 0x01 || ah == 0x11) {
            uint32_t flags = 0;
            uc_reg_read(uc, UC_X86_REG_EFLAGS, &flags);
            flags |= 0x40; /* zero flag: no key waiting */
            uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags);
        }
        uint32_t v = 0; uc_reg_write(uc, UC_X86_REG_AX, &v);
    } else if (intno == 0x1A && ah == 0x00) { /* BIOS tick count */
        uint32_t v = (st->ticks >> 16) & 0xFFFF;
        uc_reg_write(uc, UC_X86_REG_CX, &v);
        v = st->ticks & 0xFFFF;
        uc_reg_write(uc, UC_X86_REG_DX, &v);
        st->ticks++;
    }
}

static void hook_block(uc_engine *uc, uint64_t address, uint32_t size,
                       void *user) {
    (void)address; (void)size;
    st_state *st = user;
    if (++st->block_hook_count % 2000) return;
    st->ticks++;
    uint32_t ticks = st->ticks;
    uc_mem_write(uc, 0x46C, &ticks, 4);
    if (classic_cancelled(st->engine)) {
        st->cancelled = 1;
        uc_emu_stop(uc);
    } else if (st->deadline && classic_now() > st->deadline) {
        st->timed_out = 1;
        uc_emu_stop(uc);
    }
}

/* ---------------- Guest call machinery ---------------- */

static void guest_push(st_state *st, uint16_t value) {
    uint16_t sp = (uint16_t)(reg16(st->uc, UC_X86_REG_SP) - 2);
    uint16_t ss = reg16(st->uc, UC_X86_REG_SS);
    uc_mem_write(st->uc, (uint32_t)ss * 16 + sp, &value, 2);
    uint32_t v = sp;
    uc_reg_write(st->uc, UC_X86_REG_SP, &v);
}

static void setup_regs(st_state *st, uint16_t func) {
    uc_engine *uc = st->uc;
    uint32_t v;
    v = STACK_SEG;    uc_reg_write(uc, UC_X86_REG_SS, &v);
    v = STACK_TOP;    uc_reg_write(uc, UC_X86_REG_SP, &v);
    v = st->res_seg;  uc_reg_write(uc, UC_X86_REG_DS, &v);
    v = st->res_seg;  uc_reg_write(uc, UC_X86_REG_ES, &v);
    v = st->buf_off;  uc_reg_write(uc, UC_X86_REG_SI, &v);
    v = st->buf_off;  uc_reg_write(uc, UC_X86_REG_DI, &v);
    v = st->res_bx;   uc_reg_write(uc, UC_X86_REG_BX, &v);
    v = 0;            uc_reg_write(uc, UC_X86_REG_CX, &v);
    v = 0;            uc_reg_write(uc, UC_X86_REG_DX, &v);
    v = 0;            uc_reg_write(uc, UC_X86_REG_BP, &v);
    v = func;         uc_reg_write(uc, UC_X86_REG_AX, &v);
    v = st->ent_seg;  uc_reg_write(uc, UC_X86_REG_CS, &v);
    v = st->ent_off;  uc_reg_write(uc, UC_X86_REG_IP, &v);
    guest_push(st, SENTINEL_SEG); /* far return -> sentinel */
    guest_push(st, 0x0000);
}

/* Deliver IRQ7 through IVT vector 0x0F. Returns entry PC or -1. */
static int64_t vector_irq(st_state *st) {
    uint8_t vec[4];
    uc_mem_read(st->uc, (0x08 + SB_IRQ) * 4, vec, 4);
    uint16_t off = (uint16_t)(vec[0] | vec[1] << 8);
    uint16_t seg = (uint16_t)(vec[2] | vec[3] << 8);
    if (!seg && !off) return -1;
    uint32_t flags = 0;
    uc_reg_read(st->uc, UC_X86_REG_EFLAGS, &flags);
    guest_push(st, (uint16_t)flags);
    guest_push(st, reg16(st->uc, UC_X86_REG_CS));
    guest_push(st, reg16(st->uc, UC_X86_REG_IP));
    uint32_t v = seg; uc_reg_write(st->uc, UC_X86_REG_CS, &v);
    v = off;          uc_reg_write(st->uc, UC_X86_REG_IP, &v);
    return (int64_t)seg * 16 + off;
}

typedef enum {
    RUN_CLEAN,     /* returned to sentinel */
    RUN_CANCELLED,
    RUN_TIMEOUT,   /* watchdog deadline */
    RUN_FAULT,     /* uc_emu_start error */
    RUN_STALLED,   /* stopped without IRQ pending / no IRQ vector */
    RUN_SILENCE,   /* finished: SILENCE_LIMIT silent DMA blocks */
    RUN_MAXBLOCKS
} run_result;

/* Emulation loop for one guest call (apply or speak), following the
 * reference harness: run until sentinel, delivering DMA blocks + IRQ7
 * as they are armed. PCM is streamed from sb_commit. */
static run_result run_loop(st_state *st, uc_err *fault) {
    int clean = 0;
    run_result result = RUN_STALLED;
    uint64_t pc = (uint64_t)st->ent_seg * 16 + st->ent_off;
    *fault = UC_ERR_OK;
    for (int i = 0; i < MAX_BLOCKS + 64; i++) {
        uc_err err = uc_emu_start(st->uc, pc, SENTINEL, 0, MAX_INSNS);
        if (err != UC_ERR_OK) {
            *fault = err;
            result = RUN_FAULT;
            break;
        }
        if (st->cancelled || classic_cancelled(st->engine)) {
            result = RUN_CANCELLED;
            break;
        }
        if (st->timed_out) {
            result = RUN_TIMEOUT;
            break;
        }
        uint32_t here = (uint32_t)reg16(st->uc, UC_X86_REG_CS) * 16 +
                        reg16(st->uc, UC_X86_REG_IP);
        if (here == SENTINEL) {
            clean = 1;
            result = RUN_CLEAN;
            break;
        }
        if (!st->sb.irq_pending) {
            /* Instruction budget exhausted or guest stopped without
             * arming DMA. Deadline may also have passed between hooks. */
            result = (st->deadline && classic_now() > st->deadline)
                         ? RUN_TIMEOUT : RUN_STALLED;
            break;
        }
        st->sb.irq_pending = 0;
        if (sb_commit(st)) { /* callback abort */
            result = RUN_CANCELLED;
            break;
        }
        if (st->sb.finished) { result = RUN_SILENCE; break; }
        if (st->sb.blocks >= MAX_BLOCKS) { result = RUN_MAXBLOCKS; break; }
        int64_t next = vector_irq(st);
        if (next < 0) { result = RUN_STALLED; break; }
        pc = (uint64_t)next;
    }
    st->dirty = !clean;
    return result;
}

static void reset_call_state(st_state *st) {
    sb_reset(&st->sb);
    st->ticks = 0;
    st->block_hook_count = 0;
    st->cancelled = 0;
    st->timed_out = 0;
}

/* Apply the settings block via AL=2. */
static run_result apply_params(st_state *st, uc_err *fault) {
    reset_call_state(st);
    uint32_t addr = (uint32_t)st->res_seg * 16 + st->buf_off + PARAM_OFF;
    uc_mem_write(st->uc, addr, st->params, sizeof(st->params));
    setup_regs(st, FN_INIT);
    return run_loop(st, fault);
}

/* Build (or rebuild) the emulator from the pristine image. On rebuild,
 * stored params are re-applied, exactly as the reference harness. */
static classic_status ensure_built(classic_engine *engine, st_state *st) {
    st->just_rebuilt = 0;
    if (st->uc && !st->dirty) return CLASSIC_OK;
    if (st->uc) { uc_close(st->uc); st->uc = NULL; }
    st->dirty = 0;
    st->just_rebuilt = 1;
    uc_engine *uc = NULL;
    uc_err err = uc_open(UC_ARCH_X86, UC_MODE_16, &uc);
    if (err != UC_ERR_OK)
        return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                            "SmoothTalker: uc_open failed: %s",
                            uc_strerror(err));
    st->uc = uc;
    err = uc_mem_map(uc, 0, MEM_SIZE, UC_PROT_ALL);
    if (err == UC_ERR_OK)
        err = uc_mem_write(uc, 0, st->image, st->image_size);
    uc_hook hook;
    if (err == UC_ERR_OK)
        err = uc_hook_add(uc, &hook, UC_HOOK_INSN, (void *)hook_in, st,
                          1, 0, UC_X86_INS_IN);
    if (err == UC_ERR_OK)
        err = uc_hook_add(uc, &hook, UC_HOOK_INSN, (void *)hook_out, st,
                          1, 0, UC_X86_INS_OUT);
    if (err == UC_ERR_OK)
        err = uc_hook_add(uc, &hook, UC_HOOK_INTR, (void *)hook_intr, st,
                          1, 0);
    if (err == UC_ERR_OK)
        err = uc_hook_add(uc, &hook, UC_HOOK_BLOCK, (void *)hook_block, st,
                          1, 0);
    if (err != UC_ERR_OK) {
        uc_close(uc);
        st->uc = NULL;
        return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                            "SmoothTalker: guest setup failed: %s",
                            uc_strerror(err));
    }
    if (st->params_set) {
        uc_err fault;
        run_result r = apply_params(st, &fault);
        if (r == RUN_FAULT)
            return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                                "SmoothTalker: parameter apply faulted: %s",
                                uc_strerror(fault));
        if (r == RUN_CANCELLED)
            return classic_fail(engine, CLASSIC_ERR_CANCELLED,
                                "SmoothTalker: cancelled while applying parameters");
        if (r == RUN_TIMEOUT)
            return classic_fail(engine, CLASSIC_ERR_TIMEOUT,
                                "SmoothTalker: parameter apply timed out");
        /* Silence/stall during apply: reference harness ignores the
         * outcome and marks the guest dirty via run_loop; keep going. */
    }
    return CLASSIC_OK;
}

/* ---------------- Parameter mapping ---------------- */

/* Measured speed relative to rate index 5 (durations from the spike
 * sweep: 6.731 6.274 5.695 5.094 4.643 4.256 3.937 3.628 3.322 3.059 s). */
static const double rate_multiplier_table[10] = {
    4.256/6.731, 4.256/6.274, 4.256/5.695, 4.256/5.094, 4.256/4.643,
    1.0,
    4.256/3.937, 4.256/3.628, 4.256/3.322, 4.256/3.059,
};
/* Measured median F0 per pitch index (spike sweep), relative to index 5. */
static const double pitch_multiplier_table[10] = {
    52.0/91, 60.0/91, 70.0/91, 75.0/91, 81.0/91,
    1.0,
    101.0/91, 113.0/91, 130.0/91, 154.0/91,
};

static int nearest_index(const double table[10], double multiplier) {
    if (!(multiplier > 0) || isnan(multiplier)) multiplier = 1.0;
    int best = 5;
    double best_err = 1e30;
    for (int i = 0; i < 10; i++) {
        double err = fabs(log(table[i] / multiplier));
        if (err < best_err) { best_err = err; best = i; }
    }
    return best;
}

static int clamp_index(int v) { return v < 0 ? 0 : v > 9 ? 9 : v; }

/* ---------------- Public (internal) entry points ---------------- */

classic_status st_load(classic_engine *engine) {
    st_destroy(engine);
    size_t size = 0;
    classic_status status;
    uint8_t *raw = classic_read_file(engine, engine->base_path, MAX_IMAGE,
                                     &size, &status);
    if (!raw) return status;
    if (size <= DUMP_HDR || memcmp(raw, "SBR1", 4) != 0) {
        free(raw);
        return classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                            "SmoothTalker: engine image '%s' has a bad "
                            "magic header (expected SBR1)",
                            classic_basename(engine->base_path));
    }
    uint16_t fields[6];
    memcpy(fields, raw + 4, sizeof(fields));
    if (!(fields[5] & 1)) {
        free(raw);
        return classic_fail(engine, CLASSIC_ERR_FILE_INVALID,
                            "SmoothTalker: engine image '%s' was captured "
                            "without SBTALKER resident",
                            classic_basename(engine->base_path));
    }
    st_state *st = calloc(1, sizeof(*st));
    if (!st) {
        free(raw);
        return classic_fail(engine, CLASSIC_ERR_NO_MEMORY,
                            "SmoothTalker: out of memory");
    }
    st->engine = engine;
    st->res_seg = fields[0];
    st->res_bx = fields[1];
    st->ent_off = fields[2];
    st->ent_seg = fields[3];
    st->buf_off = (uint16_t)((st->res_bx + 0x20) & 0xFFFF);
    st->image_size = size - DUMP_HDR;
    st->image = malloc(st->image_size);
    if (!st->image) {
        free(raw);
        free(st);
        return classic_fail(engine, CLASSIC_ERR_NO_MEMORY,
                            "SmoothTalker: out of memory");
    }
    memcpy(st->image, raw + DUMP_HDR, st->image_size);
    free(raw);
    st->gain = 1.0;
    engine->impl = st;
    /* Bring the guest up now so a broken image fails at load, not at
     * first utterance. Default params are applied on first synthesis
     * (configure), as in the reference harness. */
    status = ensure_built(engine, st);
    if (status != CLASSIC_OK) {
        st_destroy(engine);
        return status;
    }
    return CLASSIC_OK;
}

classic_status st_synthesise(classic_engine *engine, const uint8_t *text,
                             size_t text_len,
                             const classic_params *params) {
    st_state *st = engine->impl;
    if (!st)
        return classic_fail(engine, CLASSIC_ERR_NOT_LOADED,
                            "SmoothTalker: no engine image loaded");
    if (text_len > MAX_TEXT)
        return classic_fail(engine, CLASSIC_ERR_BAD_ARGUMENT,
                            "SmoothTalker: chunk of %zu chars exceeds the "
                            "255-char engine limit; chunk the text first",
                            text_len);
    if (text_len == 0) return CLASSIC_OK;

    int rate = (params->native_flags & CLASSIC_NATIVE_RATE)
                   ? clamp_index(params->native_rate)
                   : nearest_index(rate_multiplier_table,
                                   params->rate_multiplier);
    int pitch = (params->native_flags & CLASSIC_NATIVE_PITCH)
                    ? clamp_index(params->native_pitch)
                    : nearest_index(pitch_multiplier_table,
                                    params->pitch_multiplier);
    int volume;
    st->gain = 1.0;
    if (params->native_flags & CLASSIC_NATIVE_VOLUME) {
        volume = clamp_index(params->native_volume);
    } else if (params->volume <= 0) {
        volume = 5;
        st->gain = 0.0; /* volume 0 = silence, engine still runs */
    } else {
        volume = clamp_index((int)lrint(5.0 * params->volume));
    }
    st->params[0] = 0; /* gender: no effect on this build */
    st->params[1] = params->tone ? 1 : 0;
    st->params[2] = (uint16_t)volume;
    st->params[3] = (uint16_t)pitch;
    st->params[4] = (uint16_t)rate;
    st->params_set = 1;
    st->deadline = classic_now() + SYNTH_DEADLINE_S;

    /* configure(): rebuild if dirty (params applied inside), otherwise
     * apply params to the resident guest. Every utterance, as reference. */
    classic_status status = ensure_built(engine, st);
    if (status != CLASSIC_OK) { st->deadline = 0; return status; }
    if (!st->just_rebuilt) {
        uc_err fault;
        run_result r = apply_params(st, &fault);
        if (r == RUN_FAULT) {
            st->deadline = 0;
            return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                                "SmoothTalker: parameter apply faulted: %s",
                                uc_strerror(fault));
        }
        if (r == RUN_CANCELLED) {
            st->deadline = 0;
            return classic_fail(engine, CLASSIC_ERR_CANCELLED,
                                "SmoothTalker: cancelled");
        }
        if (r == RUN_TIMEOUT) {
            st->deadline = 0;
            return classic_fail(engine, CLASSIC_ERR_TIMEOUT,
                                "SmoothTalker: parameter apply timed out");
        }
        if (st->dirty) { /* apply ended abnormally; rebuild cleanly */
            status = ensure_built(engine, st);
            if (status != CLASSIC_OK) { st->deadline = 0; return status; }
        }
    }

    /* speak(): length byte + text + CR NUL + padding, 0x100 bytes. */
    uint8_t payload[0x100];
    memset(payload, 0, sizeof(payload));
    payload[0] = (uint8_t)text_len;
    memcpy(payload + 1, text, text_len);
    payload[1 + text_len] = '\r';
    reset_call_state(st);
    uc_mem_write(st->uc, (uint32_t)st->res_seg * 16 + st->buf_off,
                 payload, sizeof(payload));
    setup_regs(st, FN_SPEAK);
    uc_err fault;
    run_result r = run_loop(st, &fault);
    st->deadline = 0;
    switch (r) {
    case RUN_CLEAN:
        if (engine->samples_emitted == 0)
            return classic_fail(engine, CLASSIC_ERR_ENGINE_ERROR,
                                "SmoothTalker: engine produced no audio");
        return CLASSIC_OK;
    case RUN_SILENCE:
    case RUN_MAXBLOCKS:
    case RUN_STALLED:
        /* The reference harness returns whatever PCM was captured and
         * rebuilds the guest next time. Keep that behaviour when audio
         * was produced, but say so in last_error; with no audio it is
         * a loud timeout/stall failure. */
        if (engine->samples_emitted > 0) {
            classic_warn(engine,
                         "SmoothTalker: utterance ended via %s after %d "
                         "DMA blocks; guest will be rebuilt",
                         r == RUN_SILENCE ? "silence blocks" :
                         r == RUN_MAXBLOCKS ? "block limit" : "stall",
                         st->sb.blocks);
            return CLASSIC_OK;
        }
        return classic_fail(engine, CLASSIC_ERR_TIMEOUT,
                            "SmoothTalker: engine stalled with no audio "
                            "(%d DMA blocks)", st->sb.blocks);
    case RUN_CANCELLED:
        return classic_fail(engine, CLASSIC_ERR_CANCELLED,
                            "SmoothTalker: cancelled");
    case RUN_TIMEOUT:
        return classic_fail(engine, CLASSIC_ERR_TIMEOUT,
                            "SmoothTalker: synthesis exceeded %.0f s "
                            "watchdog", SYNTH_DEADLINE_S);
    case RUN_FAULT:
    default:
        return classic_fail(engine, CLASSIC_ERR_GUEST_FAULT,
                            "SmoothTalker: emulation fault: %s",
                            uc_strerror(fault));
    }
}

void st_destroy(classic_engine *engine) {
    st_state *st = engine->impl;
    if (!st) return;
    engine->impl = NULL;
    if (st->uc) uc_close(st->uc);
    free(st->image);
    free(st->scratch);
    free(st);
}
