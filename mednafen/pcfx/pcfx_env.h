#ifndef PCFX_ENV_H
#define PCFX_ENV_H
/* Every environment-variable knob of the emulator core, in one place.
 *
 * RULE: getenv() is called only here, in PCFXEnv_Init(), at init time.  Emulation code reads the parsed values from
 * `pcfx_env` (or the v810_fit_* globals); it never calls getenv() itself, and never in a hot loop.  The fields start at
 * their defaults (static initializers), so code that runs before PCFXEnv_Init() (unit tests that #include one source
 * file) still sees the defaults.  To add a knob: add a field, its default in pcfx_env.c and its getenv in PCFXEnv_Init. */

#ifdef __cplusplus
extern "C" {
#endif

struct PCFXEnv
{
 /* ---- V810 CPU traces / diagnostics ---- */
 int psw_trace;                 /* PCFXEMU_PSW_TRACE: 1 PSW.ID changes, 2 interrupt recalcs */
 unsigned long psw_trace_from;  /* PCFXEMU_PSW_TRACE_FROM */
 int irq_trace;                 /* PCFXEMU_IRQ_TRACE: 1 accepted IRQs + asserts, 2 timer/KING/... sources */
 unsigned long irq_trace_from;  /* PCFXEMU_IRQ_TRACE_FROM */
 int misalign;                  /* PCFXEMU_MISALIGN */
 const char *ktrace_out;        /* V810_KTRACE_OUT */
 unsigned ktrace_from;          /* V810_KTRACE_FROM */
 unsigned ktrace_fields;        /* V810_KTRACE_FIELDS (10) */
 const char *page_trace;        /* V810_PAGE_TRACE */
 unsigned long long page_trace_max; /* V810_PAGE_TRACE_MAX */
 const char *pgo_out;           /* V810_PGO_OUT */
 const char *prof_out;          /* V810_PROF_OUT */
 const char *prof_pen_out;      /* V810_PROF_PEN_OUT */

 /* ---- interrupt controller ---- */
 int late_irq;                  /* PCFXEMU_LATE_IRQ (-1 off) */
 int late_irq_log;              /* PCFXEMU_LATE_IRQ_LOG */

 /* ---- VDC ---- */
 int vdc_trace;                 /* PCFXEMU_VDC_TRACE: 1 CR writes, 2 VBlank tests */

 /* ---- bus model (shell/emu/core.c) ---- */
 int bushold_r, bushold_w, bushold_mask, bushold_close;  /* PCFX_BUSHOLD_R/_W/_MASK/_CLOSE */
 int iodrain;                   /* PCFX_IODRAIN */
 int timer_extra;               /* PCFX_TIMER_EXTRA */
 int kswitch_r;                 /* PCFX_KSWITCH_R */
 int kread_first, kread_idle;   /* PCFX_KREAD_FIRST / PCFX_KREAD_IDLE */
 int io_wq;                     /* PCFX_IO_WQ */
 int fit_lddrain, fit_ldadj, fit_ldwin;  /* PCFXEMU_FIT_LDDRAIN / _LDADJ / _LDWIN */
 const char *watch;             /* PCFXEMU_WATCH */
 long watch_max;                /* PCFXEMU_WATCH_MAX (64) */

 /* ---- sound ---- */
 int psg_lfo_reset;             /* PCFX_PSG_LFO_RESET (0x80): the PSG's R09 after a reset; 0 lets channel 2 play in programs that forget it */

 /* ---- KING / VCE ---- */
 int rainbow_stats;             /* PCFX_RAINBOW_STATS (set and not "0") */
 int scsi_backpressure_stats;   /* PCFX_SCSI_BACKPRESSURE_STATS */
 int king_dma_erratum;          /* PCFX_KING_DMA_ERRATUM=1 */
 int king_pio_erratum;          /* PCFX_KING_PIO_ERRATUM (1; =0 off) */
 int king_rst_irq_hold;         /* PCFX_KING_RST_IRQ_HOLD (1; =0 off): SCSIBK.I held while RST is asserted */
 int tetsu_follow;              /* PCFX_TETSU_FOLLOW=1 */
 int vce_open_bus;              /* PCFX_VCE_OPEN_BUS */
 int palette_dots;              /* PCFX_PALETTE_DOTS (1; =0 off) */
 int palette_dots_log;          /* PCFX_PALETTE_DOTS_LOG=1 */
 int rainbow_mcu_compare;       /* PCFX_RAINBOW_MCU_COMPARE */
 int king_trace;                /* PCFXEMU_KING_TRACE=1 */
 unsigned king_trace_frame;     /* PCFXEMU_KING_TRACE_FRAME */
 int sa_latch;                  /* PCFX_KING_SA_LATCH (0: HSYNC's end) */
 const char *affine_trace;      /* PCFXEMU_AFFINE_TRACE (file) */
 const char *kbus_phase_csv;    /* PCFX_KBUS_PHASE_CSV */
 const char *kbus_pc_csv;       /* PCFX_KBUS_PC_CSV */
 int fit_iow, fit_ioi, fit_ior; /* PCFXEMU_FIT_IOW / _IOI / _IOR */
 int fit_vdcw, fit_vdcr;        /* PCFXEMU_FIT_VDCW / _VDCR */
 int hidden_rot_fetch;          /* PCFX_HIDDEN_ROT_FETCH (1; =0 off) */
 int iohold_a, iohold_b;        /* PCFX_IOHOLD_A / _B */
 int fit_irq_kramw;             /* PCFXEMU_FIT_IRQ_KRAMW */
 int kramw_stats;               /* PCFXEMU_KRAMW_STATS=1 */
 int sa_debug;                  /* PCFX_SA_DEBUG */
 int king_strict_affine;        /* PCFXEMU_KING_STRICT_AFFINE=1 */
 int king_rot_both_halves_draw; /* PCFXEMU_KING_ROT_BOTH_HALVES=draw */
 int king_rot_sub;              /* PCFX_KING_ROT_SUB (1) */
 int king_rot_yofs;             /* PCFX_KING_ROT_YOFS */
 int chroma_filter;             /* PCFX_CHROMA_FILTER=1 */
 int debug_hide_layers;         /* PCFX_DEBUG_HIDE_LAYERS (bitmask) */

 /* ---- HuC6273 ---- */
 const char *huc_log;           /* HUC_LOG (file) */
 int huc_log_from, huc_log_to;  /* HUC_LOG_FROM / HUC_LOG_TO */

 /* ---- CD drive ---- */
 int cd_media_cdr;              /* PCFXEMU_CD_MEDIA=c... */
 int cd_seek_old;               /* PCFXEMU_CD_SEEK_OLD */
 float cd_seek_scale;           /* PCFXEMU_CD_SEEK_SCALE / 100 (0.90) */
 int cd_sel_tick;               /* PCFX_CD_SEL_TICK (1; =0 off) */
 int sel_bsy_us[2];             /* PCFXEMU_SEL_BSY_US=a[,b] (-1: default) */
 int status_req_us[2];          /* PCFXEMU_STATUS_REQ_US=a[,b] (-1: default) */
 int bsy_free_us[2];            /* PCFXEMU_BSY_FREE_US=a[,b] (-1: default) */
 int subq_byte_us;              /* PCFXEMU_SUBQ_BYTE_US (-1: default) */
 int cd_latency_set; float cd_latency;     /* PCFXEMU_CD_LATENCY (fields) */
 int cd_rst_hold_set; float cd_rst_hold_us; /* PCFXEMU_CD_RST_HOLD_US */
 int cd_spindown_set; float cd_spindown_ms; /* PCFXEMU_CD_SPINDOWN_MS */
 int cd_no_reset_model;         /* PCFXEMU_CD_NO_RESET_MODEL */
 int cd_no_spinup;              /* PCFXEMU_CD_NO_SPINUP */
 int cd_legacy;                 /* PCFXEMU_CD_LEGACY */
 unsigned xa_dropout_count;     /* PCFX_XA_DROPOUT: first read of each listed LBA */
 unsigned xa_dropout_lba[32];
 unsigned cd_stall_count;       /* PCFX_CD_STALL=lba:fields,...: the drive retries that sector once */
 unsigned cd_stall_lba[32];
 unsigned cd_stall_fields[32];
 unsigned cd_bad_count;         /* PCFX_CD_BAD=lba,...: sectors no reread gets (every read fails) */
 unsigned cd_bad_lba[32];
 int cd_run_in;                 /* PCFX_CD_RUN_IN=off: a data track is found whatever the end of its pregap is like (docs/cd-run-in.md) */
 int cd_hang_starting;          /* PCFX_CD_HANG unset or "starting" (off: none): GET DIR INFO sent while the drive starts up after a reset is never answered */
 unsigned cd_hang_count;        /* PCFX_CD_HANG=OP:N,@LBA,...: the N-th command OP (hex) is never answered; a read stops at LBA */
 int cd_hang_op[32];            /* -1: an LBA */
 unsigned cd_hang_at[32];
 int cd_subq_hang;              /* PCFX_CD_SUBQ_HANG=off|command|data|status (0..3): the first DDh after the end of the audio never ends */
 int cd_trace;                  /* PCFXEMU_CD_TRACE */
 int cd_disc_id;                /* PCFXEMU_CD_DISC_ID (hex, -1: none) */

 /* ---- frontend-side core knobs ---- */
 int gamepatch_debug;           /* PCFX_GAMEPATCH_DEBUG */
 int odd_field_top;             /* PCFXEMU_ODD_FIELD_TOP=1 */
 int warn_root_save;            /* PCFX_WARN_ROOT_SAVE=0 silences BIOS root file warnings */
 int hle_bios;                  /* PCFX_HLE_BIOS: 0=auto fallback, 1=force HLE, 2=real only */
};

extern struct PCFXEnv pcfx_env;

/* V810 timing fit knobs (PCFXEMU_FIT_<NAME>), see v810_cpu.c */
extern int v810_fit_refill, v810_fit_unc_seq, v810_fit_unc_data, v810_fit_unc_io, v810_fit_unc_branch, v810_fit_irq_pre,
           v810_fit_irq_post, v810_fit_rom_wait;
extern int v810_fit_fill_lat, v810_fit_fill_word, v810_fit_fill_ahead, v810_fit_fill_bre, v810_fit_fill_ad;
extern int v810_fit_div_short, v810_fit_busy;

/* Reads the environment once (later calls do nothing).  Called at emulator init (LoadCommon, SCSICD_Init, ...). */
void PCFXEnv_Init(void);
/* Reads it again (tests that change the environment). */
void PCFXEnv_Reload(void);

#ifdef __cplusplus
}
#endif
#endif
