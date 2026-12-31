/* The only place the emulator core calls getenv(): see pcfx_env.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pcfx_env.h"

/* V810 fit knobs: the defaults are the fitted values (rationale in v810_cpu.c, next to v810_ram_data_n). */
int v810_fit_refill = 6, v810_fit_unc_seq = 0, v810_fit_unc_data = 1, v810_fit_unc_io = 2, v810_fit_unc_branch = 1, v810_fit_irq_pre = 14,
    v810_fit_irq_post = 36, v810_fit_rom_wait = 2;
int v810_fit_fill_lat = 11, v810_fit_fill_word = 1, v810_fit_fill_ahead = 0, v810_fit_fill_bre = 0, v810_fit_fill_ad = 0;
int v810_fit_div_short = 1, v810_fit_busy = 1;

struct PCFXEnv pcfx_env =
{
 .ktrace_fields = 10,
 .page_trace_max = 100000000ull,
 .late_irq = -1,
 .bushold_r = 1115, .bushold_w = 22, .bushold_mask = 0x14C, .bushold_close = 1,
 .iodrain = 3, .timer_extra = 1, .kswitch_r = 3,
 .kread_first = 0, .kread_idle = 16, .io_wq = 1,
 .fit_lddrain = 0, .fit_ldadj = -3, .fit_ldwin = 3,
 .watch_max = 64,
 .warn_root_save = 1,
 .king_pio_erratum = 1,
 .king_rst_irq_hold = 1,
 .psg_lfo_reset = 0x80,
 .palette_dots = 1,
 .fit_iow = 6, .fit_ioi = 0, .fit_ior = 4,
 .fit_vdcw = 16, .fit_vdcr = 16,
 .hidden_rot_fetch = 1,
 .iohold_a = 330, .iohold_b = 0,
 .fit_irq_kramw = 36,
 .king_rot_sub = 1,
 .huc_log_to = 1 << 30,
 .cd_seek_scale = 0.90f,
 .cd_sel_tick = 1,
 .sel_bsy_us = { -1, -1 }, .status_req_us = { -1, -1 }, .bsy_free_us = { -1, -1 },
 .subq_byte_us = -1,
 .cd_disc_id = -1,
 .cd_hang_starting = 1,
 .xa_dropout_count = 0,
};

static int env_done;

#ifndef PCFX_WASM
static const char *S(const char *n) { const char *e = getenv(n); return (e && *e) ? e : NULL; }
static void I(const char *n, int *v) { const char *e = S(n); if(e) *v = atoi(e); }
static void IX(const char *n, int *v) { const char *e = S(n); if(e) *v = (int)strtol(e, NULL, 0); }
static void F(const char *n, int *set, float *v) { const char *e = S(n); if(e) { *set = 1; *v = (float)atof(e); } }
static int On(const char *n) { const char *e = S(n); return e && e[0] != '0'; }       /* set and not "0" */
static int Is1(const char *n) { const char *e = S(n); return e && e[0] == '1'; }
static int Not0(const char *n, int def) { const char *e = S(n); return e ? e[0] != '0' : def; }
static void Pair(const char *n, int v[2]) { const char *e = S(n); int a, b; if(e) { int k = sscanf(e, "%d,%d", &a, &b); if(k >= 1) { v[0] = a; v[1] = k >= 2 ? b : a; } } }
#endif

void PCFXEnv_Reload(void)
{
 env_done = 1;
#ifndef PCFX_WASM	/* the browser runtime has no process environment: the defaults */
 struct PCFXEnv *E = &pcfx_env;
 const char *e;
 static const struct { const char *n; int *v; } K[] = {
  { "PCFXEMU_FIT_REFILL", &v810_fit_refill }, { "PCFXEMU_FIT_UNC_SEQ", &v810_fit_unc_seq }, { "PCFXEMU_FIT_UNC_DATA", &v810_fit_unc_data },
  { "PCFXEMU_FIT_UNC_IO", &v810_fit_unc_io }, { "PCFXEMU_FIT_UNC_BRANCH", &v810_fit_unc_branch }, { "PCFXEMU_FIT_IRQ_PRE", &v810_fit_irq_pre },
  { "PCFXEMU_FIT_IRQ_POST", &v810_fit_irq_post }, { "PCFXEMU_FIT_ROM_WAIT", &v810_fit_rom_wait },
  { "PCFXEMU_FIT_FILL_LAT", &v810_fit_fill_lat }, { "PCFXEMU_FIT_FILL_WORD", &v810_fit_fill_word }, { "PCFXEMU_FIT_FILL_AHEAD", &v810_fit_fill_ahead },
  { "PCFXEMU_FIT_FILL_BRE", &v810_fit_fill_bre }, { "PCFXEMU_FIT_FILL_AD", &v810_fit_fill_ad },
  { "PCFXEMU_FIT_DIV_SHORT", &v810_fit_div_short }, { "PCFXEMU_FIT_BUSY", &v810_fit_busy } };
 unsigned i;
 for(i = 0; i < sizeof(K) / sizeof(K[0]); i++) I(K[i].n, K[i].v);

 /* CPU */
 e = S("PCFXEMU_PSW_TRACE"); E->psw_trace = e ? atoi(e) : 0;
 e = S("PCFXEMU_PSW_TRACE_FROM"); E->psw_trace_from = e ? (unsigned long)atol(e) : 0;
 e = S("PCFXEMU_IRQ_TRACE"); E->irq_trace = e ? atoi(e) : 0;
 e = S("PCFXEMU_IRQ_TRACE_FROM"); E->irq_trace_from = e ? (unsigned long)atol(e) : 0;
 e = getenv("PCFXEMU_MISALIGN"); E->misalign = e ? atoi(e) : 0;
 E->ktrace_out = S("V810_KTRACE_OUT");
 e = S("V810_KTRACE_FROM"); if(e) E->ktrace_from = (unsigned)strtoul(e, 0, 10);
 e = S("V810_KTRACE_FIELDS"); if(e) E->ktrace_fields = (unsigned)strtoul(e, 0, 10);
 E->page_trace = getenv("V810_PAGE_TRACE");
 e = getenv("V810_PAGE_TRACE_MAX"); if(e) E->page_trace_max = strtoull(e, 0, 10);
 E->pgo_out = getenv("V810_PGO_OUT");
 E->prof_out = getenv("V810_PROF_OUT");
 E->prof_pen_out = getenv("V810_PROF_PEN_OUT");

 /* interrupts, VDC */
 I("PCFXEMU_LATE_IRQ", &E->late_irq);
 I("PCFXEMU_LATE_IRQ_LOG", &E->late_irq_log);
 e = S("PCFXEMU_VDC_TRACE"); E->vdc_trace = e ? atoi(e) : 0;

 /* bus model */
 I("PCFX_BUSHOLD_R", &E->bushold_r); I("PCFX_BUSHOLD_W", &E->bushold_w);
 IX("PCFX_BUSHOLD_MASK", &E->bushold_mask); I("PCFX_BUSHOLD_CLOSE", &E->bushold_close);
 I("PCFX_IODRAIN", &E->iodrain); I("PCFX_TIMER_EXTRA", &E->timer_extra); I("PCFX_KSWITCH_R", &E->kswitch_r);
 I("PCFX_KREAD_FIRST", &E->kread_first); I("PCFX_KREAD_IDLE", &E->kread_idle); I("PCFX_IO_WQ", &E->io_wq);
 I("PCFXEMU_FIT_LDDRAIN", &E->fit_lddrain); I("PCFXEMU_FIT_LDADJ", &E->fit_ldadj); I("PCFXEMU_FIT_LDWIN", &E->fit_ldwin);
 E->watch = S("PCFXEMU_WATCH");
 e = S("PCFXEMU_WATCH_MAX"); if(e) E->watch_max = atol(e);

 /* sound */
 IX("PCFX_PSG_LFO_RESET", &E->psg_lfo_reset);

 /* KING / VCE */
 E->rainbow_stats = On("PCFX_RAINBOW_STATS");
 E->scsi_backpressure_stats = On("PCFX_SCSI_BACKPRESSURE_STATS");
 E->king_dma_erratum = Is1("PCFX_KING_DMA_ERRATUM");
 E->king_pio_erratum = Not0("PCFX_KING_PIO_ERRATUM", 1);
 E->king_rst_irq_hold = Not0("PCFX_KING_RST_IRQ_HOLD", 1);
 E->tetsu_follow = Is1("PCFX_TETSU_FOLLOW");
 E->vce_open_bus = On("PCFX_VCE_OPEN_BUS");
 E->palette_dots = Not0("PCFX_PALETTE_DOTS", 1);
 E->palette_dots_log = Is1("PCFX_PALETTE_DOTS_LOG");
 E->rainbow_mcu_compare = On("PCFX_RAINBOW_MCU_COMPARE");
 E->king_trace = Is1("PCFXEMU_KING_TRACE");
 e = getenv("PCFXEMU_KING_TRACE_FRAME"); E->king_trace_frame = e ? (unsigned)atoi(e) : 0;
 I("PCFX_KING_SA_LATCH", &E->sa_latch);
 E->affine_trace = S("PCFXEMU_AFFINE_TRACE");
 E->kbus_phase_csv = S("PCFX_KBUS_PHASE_CSV");
 E->kbus_pc_csv = S("PCFX_KBUS_PC_CSV");
 I("PCFXEMU_FIT_IOW", &E->fit_iow); I("PCFXEMU_FIT_IOI", &E->fit_ioi); I("PCFXEMU_FIT_IOR", &E->fit_ior);
 I("PCFXEMU_FIT_VDCW", &E->fit_vdcw); I("PCFXEMU_FIT_VDCR", &E->fit_vdcr);
 E->hidden_rot_fetch = Not0("PCFX_HIDDEN_ROT_FETCH", 1);
 I("PCFX_IOHOLD_A", &E->iohold_a); I("PCFX_IOHOLD_B", &E->iohold_b);
 I("PCFXEMU_FIT_IRQ_KRAMW", &E->fit_irq_kramw);
 E->kramw_stats = Is1("PCFXEMU_KRAMW_STATS");
 E->sa_debug = getenv("PCFX_SA_DEBUG") != NULL;
 e = getenv("PCFXEMU_KING_STRICT_AFFINE"); E->king_strict_affine = e && !strcmp(e, "1");
 e = getenv("PCFXEMU_KING_ROT_BOTH_HALVES"); E->king_rot_both_halves_draw = e && !strcmp(e, "draw");
 e = getenv("PCFX_KING_ROT_SUB"); E->king_rot_sub = e ? atoi(e) != 0 : 1;
 e = getenv("PCFX_KING_ROT_YOFS"); E->king_rot_yofs = e ? atoi(e) : 0;
 E->chroma_filter = Is1("PCFX_CHROMA_FILTER");
 IX("PCFX_DEBUG_HIDE_LAYERS", &E->debug_hide_layers);

 /* HuC6273 */
 E->huc_log = getenv("HUC_LOG");
 e = getenv("HUC_LOG_FROM"); E->huc_log_from = e ? atoi(e) : 0;
 e = getenv("HUC_LOG_TO"); E->huc_log_to = e ? atoi(e) : (1 << 30);

 /* CD drive */
 e = getenv("PCFXEMU_CD_MEDIA"); E->cd_media_cdr = e && (e[0] == 'c' || e[0] == 'C');
 E->cd_seek_old = On("PCFXEMU_CD_SEEK_OLD");
 e = S("PCFXEMU_CD_SEEK_SCALE"); if(e) E->cd_seek_scale = (float)atof(e) / 100.0f;
 E->cd_sel_tick = Not0("PCFX_CD_SEL_TICK", 1);
 Pair("PCFXEMU_SEL_BSY_US", E->sel_bsy_us);
 Pair("PCFXEMU_STATUS_REQ_US", E->status_req_us);
 Pair("PCFXEMU_BSY_FREE_US", E->bsy_free_us);
 I("PCFXEMU_SUBQ_BYTE_US", &E->subq_byte_us);
 F("PCFXEMU_CD_LATENCY", &E->cd_latency_set, &E->cd_latency);
 F("PCFXEMU_CD_RST_HOLD_US", &E->cd_rst_hold_set, &E->cd_rst_hold_us);
 F("PCFXEMU_CD_SPINDOWN_MS", &E->cd_spindown_set, &E->cd_spindown_ms);
 E->cd_no_reset_model = On("PCFXEMU_CD_NO_RESET_MODEL");
 E->cd_no_spinup = On("PCFXEMU_CD_NO_SPINUP");
 E->cd_legacy = On("PCFXEMU_CD_LEGACY");
 E->xa_dropout_count = 0;
 e = S("PCFX_XA_DROPOUT");
 while(e)
 {
  char *end;
  unsigned long lba = strtoul(e, &end, 10);
  if(*e < '0' || *e > '9' || lba >= 450000 || (*end && *end != ',') || E->xa_dropout_count >= 32)
  {
   fprintf(stderr, "[SCSICD] PCFX_XA_DROPOUT expects up to 32 comma-separated decimal LBAs; disabled\n");
   E->xa_dropout_count = 0;
   break;
  }
  E->xa_dropout_lba[E->xa_dropout_count++] = (unsigned)lba;
  e = *end ? end + 1 : NULL;
 }
 E->cd_stall_count = 0;
 e = S("PCFX_CD_STALL");
 while(e)
 {
  char *end;
  unsigned long lba = strtoul(e, &end, 10), fields;
  if(*e < '0' || *e > '9' || *end != ':' || lba >= 450000 || E->cd_stall_count >= 32)
  {
   fprintf(stderr, "[SCSICD] PCFX_CD_STALL expects up to 32 comma-separated LBA:FIELDS pairs; disabled\n");
   E->cd_stall_count = 0;
   break;
  }
  e = end + 1;
  fields = strtoul(e, &end, 10);
  if(*e < '0' || *e > '9' || (*end && *end != ',') || fields > 3600)
  {
   fprintf(stderr, "[SCSICD] PCFX_CD_STALL expects up to 32 comma-separated LBA:FIELDS pairs; disabled\n");
   E->cd_stall_count = 0;
   break;
  }
  E->cd_stall_lba[E->cd_stall_count] = (unsigned)lba;
  E->cd_stall_fields[E->cd_stall_count++] = (unsigned)fields;
  e = *end ? end + 1 : NULL;
 }
 E->cd_bad_count = 0;
 e = S("PCFX_CD_BAD");
 while(e)
 {
  char *end;
  unsigned long lba = strtoul(e, &end, 10);
  if(*e < '0' || *e > '9' || lba >= 450000 || (*end && *end != ',') || E->cd_bad_count >= 32)
  {
   fprintf(stderr, "[SCSICD] PCFX_CD_BAD expects up to 32 comma-separated decimal LBAs; disabled\n");
   E->cd_bad_count = 0;
   break;
  }
  E->cd_bad_lba[E->cd_bad_count++] = (unsigned)lba;
  e = *end ? end + 1 : NULL;
 }
 e = S("PCFX_CD_RUN_IN");
 E->cd_run_in = !(e && !strcmp(e, "off"));
 E->cd_hang_count = 0;
 e = S("PCFX_CD_HANG");
 E->cd_hang_starting = !e;
 if(e && !strcmp(e, "off")) e = NULL;
 while(e)
 {
  char *end;
  if(!strncmp(e, "starting", 8) && (!e[8] || e[8] == ','))
  {
   E->cd_hang_starting = 1;
   e = e[8] ? e + 9 : NULL;
   continue;
  }
  const int at = *e == '@';
  unsigned long a = strtoul(e + at, &end, at ? 10 : 16), n = a;
  int bad = end == e + at || (at ? a >= 450000 : a > 0xFF) || E->cd_hang_count >= 32;
  if(!bad && !at)
  {
   bad = *end != ':';
   if(!bad) { const char *d = end + 1; n = strtoul(d, &end, 10); bad = *d < '1' || *d > '9'; }
  }
  if(bad || (*end && *end != ','))
  {
   fprintf(stderr, "[SCSICD] PCFX_CD_HANG expects up to 32 comma-separated OP:N (hex, decimal), @LBA or starting entries, or off; disabled\n");
   E->cd_hang_count = 0;
   E->cd_hang_starting = 0;
   break;
  }
  E->cd_hang_op[E->cd_hang_count] = at ? -1 : (int)a;
  E->cd_hang_at[E->cd_hang_count++] = (unsigned)n;
  e = *end ? end + 1 : NULL;
 }
 e = S("PCFX_CD_SUBQ_HANG"); if(e) E->cd_subq_hang = e[0] == 'c' ? 1 : e[0] == 'd' ? 2 : e[0] == 's' ? 3 : 0;
 E->cd_trace = On("PCFXEMU_CD_TRACE");
 { unsigned id; e = S("PCFXEMU_CD_DISC_ID"); E->cd_disc_id = (e && sscanf(e, "%x", &id) == 1 && id <= 0xFF) ? (int)id : -1; }

 /* frontend-side */
 E->gamepatch_debug = getenv("PCFX_GAMEPATCH_DEBUG") != NULL;
 E->odd_field_top = Is1("PCFXEMU_ODD_FIELD_TOP");
 E->warn_root_save = Not0("PCFX_WARN_ROOT_SAVE", 1);
 I("PCFX_HLE_BIOS", &E->hle_bios);
#endif
}

void PCFXEnv_Init(void)
{
 if(!env_done) PCFXEnv_Reload();
}
