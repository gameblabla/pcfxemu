#include "pcfx_headless_tools.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#ifdef V810_PROFILE
#include "../mednafen/hw_cpu/v810/v810_ktrace.h"
#endif

/* ---------------------------------------------------------------- symbols */
typedef struct { uint32_t addr, end; const char* name; bool code; } sym_t;
static sym_t* syms;
static size_t nsyms;
static sym_t* funcs;                /* the code symbols by address */
static size_t nfuncs;
static char* elf_data;

static uint32_t rd32(const char* p) { const uint8_t* b = (const uint8_t*)p; return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; }
static uint16_t rd16(const char* p) { const uint8_t* b = (const uint8_t*)p; return (uint16_t)(b[0] | b[1] << 8); }

static int sym_cmp(const void* a, const void* b)
{
    const sym_t* x = (const sym_t*)a;
    const sym_t* y = (const sym_t*)b;
    if(x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    return strcmp(x->name, y->name);
}

void pht_free(void)
{
    free(syms); free(funcs); free(elf_data);
    syms = funcs = NULL; elf_data = NULL; nsyms = nfuncs = 0;
}

bool pht_elf_load(const char* path)
{
    long size;
    FILE* fp = fopen(path, "rb");
    if(!fp) { perror(path); return false; }
    pht_free();
    fseek(fp, 0, SEEK_END); size = ftell(fp); rewind(fp);
    elf_data = size > 52 ? (char*)malloc((size_t)size) : NULL;
    if(!elf_data || fread(elf_data, 1, (size_t)size, fp) != (size_t)size || memcmp(elf_data, "\177ELF\1\1", 6))
    {
        fclose(fp); pht_free();
        fprintf(stderr, "%s: not a 32-bit little-endian ELF file\n", path);
        return false;
    }
    fclose(fp);
    const uint64_t n = (uint64_t)size, shoff = rd32(elf_data + 32);
    const unsigned shentsize = rd16(elf_data + 46), shnum = rd16(elf_data + 48);
#define SH(i, f) rd32(elf_data + shoff + (uint64_t)(i) * shentsize + 4 * (f))
    if(shentsize < 40 || shoff + (uint64_t)shnum * shentsize > n) goto bad;
    for(unsigned i = 0; i < shnum; i++)
    {
        if(SH(i, 1) != 2) continue;                             /* SHT_SYMTAB */
        const uint32_t off = SH(i, 4), len = SH(i, 5), link = SH(i, 6);
        if(link >= shnum || (uint64_t)off + len > n) goto bad;
        const uint32_t stroff = SH(link, 4), strlen_ = SH(link, 5);
        if(!strlen_ || (uint64_t)stroff + strlen_ > n || elf_data[stroff + strlen_ - 1]) goto bad;
        syms = (sym_t*)calloc(len / 16 + 1, sizeof(*syms));
        funcs = (sym_t*)calloc(len / 16 + 1, sizeof(*funcs));
        if(!syms || !funcs) goto bad;
        for(uint32_t k = 0; k + 16 <= len; k += 16)
        {
            const char* e = elf_data + off + k;
            const uint32_t name = rd32(e), sec = rd16(e + 14), type = e[12] & 15;
            if(name >= strlen_ || !elf_data[stroff + name] || !sec || type == 3 || type == 4) continue;     /* undefined, section, file */
            sym_t s = { rd32(e + 4), rd32(e + 4) + rd32(e + 8), elf_data + stroff + name, false };
            s.code = sec < shnum && (SH(sec, 2) & 4);           /* SHF_EXECINSTR */
            syms[nsyms++] = s;
            if(s.code) funcs[nfuncs++] = s;
        }
        qsort(funcs, nfuncs, sizeof(*funcs), sym_cmp);
        for(size_t k = 0; k < nfuncs; k++)
            if(funcs[k].end <= funcs[k].addr)                   /* no size (assembly labels): up to the next one */
                funcs[k].end = k + 1 < nfuncs && funcs[k + 1].addr > funcs[k].addr ? funcs[k + 1].addr : funcs[k].addr + 4;
        return true;
    }
#undef SH
bad:
    pht_free();
    fprintf(stderr, "%s: no usable symbol table\n", path);
    return false;
}

const char* pht_function(uint32_t pc)
{
    size_t lo = 0, hi = nfuncs;
    while(lo < hi) { const size_t m = (lo + hi) / 2; if(funcs[m].addr <= pc) lo = m + 1; else hi = m; }
    return lo && pc < funcs[lo - 1].end ? funcs[lo - 1].name : NULL;
}

/* ---------------------------------------------------------------- places and conditions */
bool pht_place(const char* text, pht_place_t* out)
{
    char t[96];
    char* end;
    uint32_t offset = 0;
    memset(out, 0, sizeof(*out));
    out->size = 4;
    if(strlen(text) >= sizeof(t)) { fprintf(stderr, "address too long: %s\n", text); return false; }
    strcpy(t, text); strcpy(out->name, text);
    const size_t n = strlen(t);
    if(n > 2 && t[n - 2] == '.' && (t[n - 1] == 'b' || t[n - 1] == 'h')) { out->size = t[n - 1] == 'b' ? 1 : 2; t[n - 2] = 0; }
    char* plus = strchr(t, '+');
    if(plus)
    {
        offset = (uint32_t)strtoul(plus + 1, &end, 0);
        if(!plus[1] || *end) { fprintf(stderr, "bad offset: %s\n", text); return false; }
        *plus = 0;
    }
    out->addr = (uint32_t)strtoul(t, &end, 0);
    if(!t[0] || *end)
    {
        const sym_t* hit = NULL;
        for(int pass = 0; pass < 2 && !hit; pass++)
            for(size_t i = 0; i < nsyms && !hit; i++)
                if(!pass ? !strcmp(syms[i].name, t) : syms[i].name[0] == '_' && !strcmp(syms[i].name + 1, t)) hit = &syms[i];
        if(!hit) { fprintf(stderr, "%s: %s\n", t, nsyms ? "no such symbol" : "not a number (names need --elf FILE)"); return false; }
        out->addr = hit->addr;
    }
    out->addr += offset;
    if(out->addr >= 0x200000u || (out->addr & (out->size - 1)))
    {
        fprintf(stderr, "%s: 0x%x is outside RAM or not aligned to %u bytes\n", text, (unsigned)out->addr, out->size);
        return false;
    }
    return true;
}

bool pht_read(PCFX_Headless* emu, const pht_place_t* p, uint32_t* value)
{
    uint32_t w;
    if(!pcfx_headless_read_ram_u32(emu, p->addr & ~3u, &w)) return false;
    w >>= 8 * (p->addr & 3);
    *value = p->size == 1 ? w & 0xFF : p->size == 2 ? w & 0xFFFF : w;
    return true;
}

bool pht_cond(const char* place, const char* op, const char* value, pht_cond_t* out)
{
    static const char* ops[] = { "==", "!=", "<", "<=", ">", ">=", "&" };
    char* end;
    bool known = false;
    memset(out, 0, sizeof(*out));
    if(!place || !op || !value) { fprintf(stderr, "a condition is ADDRESS OP VALUE\n"); return false; }
    if(!pht_place(place, &out->place)) return false;
    for(size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) known |= !strcmp(op, ops[i]);
    if(!known) { fprintf(stderr, "%s: unknown comparison (== != < <= > >= &)\n", op); return false; }
    strcpy(out->op, op);
    out->is_signed = value[0] == '-';
    out->value = out->is_signed ? (uint32_t)strtol(value, &end, 0) : (uint32_t)strtoul(value, &end, 0);
    if(!value[0] || *end) { fprintf(stderr, "%s: not a number\n", value); return false; }
    return true;
}

bool pht_cond_holds(PCFX_Headless* emu, const pht_cond_t* c)
{
    uint32_t v;
    if(!pht_read(emu, &c->place, &v)) return false;
    if(c->is_signed && c->place.size < 4) v = c->place.size == 1 ? (uint32_t)(int8_t)v : (uint32_t)(int16_t)v;
    const int64_t a = c->is_signed ? (int64_t)(int32_t)v : (int64_t)v, b = c->is_signed ? (int64_t)(int32_t)c->value : (int64_t)c->value;
    if(!strcmp(c->op, "==")) return a == b;
    if(!strcmp(c->op, "!=")) return a != b;
    if(!strcmp(c->op, "<")) return a < b;
    if(!strcmp(c->op, "<=")) return a <= b;
    if(!strcmp(c->op, ">")) return a > b;
    if(!strcmp(c->op, ">=")) return a >= b;
    return (v & c->value) != 0;
}

bool pht_print(PCFX_Headless* emu, const char* text, FILE* out)
{
    char t[96];
    unsigned long count = 1;
    char* end;
    pht_place_t p;
    snprintf(t, sizeof(t), "%s", text);
    char* colon = strrchr(t, ':');
    if(colon)
    {
        count = strtoul(colon + 1, &end, 0);
        if(!colon[1] || *end || !count) { fprintf(stderr, "bad count: %s\n", text); return false; }
        *colon = 0;
    }
    if(!pht_place(t, &p)) return false;
    if(count > (0x200000u - p.addr) / p.size) { fprintf(stderr, "%s: runs past the end of RAM\n", text); return false; }
    if(!emu) return true;                                        /* only checked */
    fprintf(out, "%s 0x%06x:", t, (unsigned)p.addr);
    for(unsigned long i = 0; i < count; i++, p.addr += p.size)
    {
        uint32_t v = 0;
        if(!pht_read(emu, &p, &v)) return false;
        if(count > 8 && i % 8 == 0) fprintf(out, "\n ");
        if(v > 0xFFFFFF) fprintf(out, " 0x%x", (unsigned)v); else fprintf(out, " %u", (unsigned)v);
    }
    fputc('\n', out);
    return true;
}

/* ---------------------------------------------------------------- contact sheet */
struct pht_sheet { uint64_t field[64]; uint8_t* pix[64]; int w[64], h[64]; unsigned n; };

pht_sheet_t* pht_sheet_new(const char* fields)
{
    pht_sheet_t* s = (pht_sheet_t*)calloc(1, sizeof(*s));
    const char* p = fields;
    while(s)
    {
        char* end;
        if(!isdigit((unsigned char)*p) || s->n == 64) break;
        s->field[s->n++] = strtoull(p, &end, 10);
        if(!*end) return s;
        if(*end != ',') break;
        p = end + 1;
    }
    free(s);
    fprintf(stderr, "--sheet: expected up to 64 field numbers, F1,F2,...: %s\n", fields);
    return NULL;
}

bool pht_sheet_field(pht_sheet_t* s, PCFX_Headless* emu, uint64_t field)
{
    for(unsigned i = 0; i < s->n; i++)
        if(s->field[i] == field && !s->pix[i] && !(s->pix[i] = pcfx_headless_copy_rgba(emu, &s->w[i], &s->h[i]))) return false;
    return true;
}

/* '0' to '9', 3 x 5, a row in 3 bits */
static const uint16_t digits[10] = { 075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717 };

bool pht_sheet_write(pht_sheet_t* s, PCFX_Headless* emu, const char* path)
{
    enum { LABEL = 14, GAP = 2 };
    unsigned have = 0, cols = 1, k = 0;
    int cw = 0, ch = 0;
    for(unsigned i = 0; i < s->n; i++) if(s->pix[i]) { have++; if(s->w[i] > cw) cw = s->w[i]; if(s->h[i] > ch) ch = s->h[i]; }
    if(!have) { fprintf(stderr, "--sheet: none of its fields was run\n"); return true; }
    while(cols * cols < have) cols++;
    const unsigned rows = (have + cols - 1) / cols;
    const int w = (int)cols * (cw + GAP) - GAP, h = (int)rows * (ch + LABEL + GAP) - GAP;
    uint8_t* o = (uint8_t*)malloc((size_t)w * (size_t)h * 4);
    if(!o) return false;
    for(size_t i = 0; i < (size_t)w * (size_t)h; i++) memcpy(o + 4 * i, "\x30\x30\x30\xff", 4);
    for(unsigned i = 0; i < s->n; i++)
    {
        if(!s->pix[i]) continue;
        const int x0 = (int)(k % cols) * (cw + GAP), y0 = (int)(k / cols) * (ch + LABEL + GAP);
        char t[24];
        k++;
        for(int y = 0; y < s->h[i]; y++)
            memcpy(o + 4 * ((size_t)(y0 + LABEL + y) * (size_t)w + (size_t)x0), s->pix[i] + 4 * (size_t)y * (size_t)s->w[i], 4 * (size_t)s->w[i]);
        snprintf(t, sizeof(t), "%llu", (unsigned long long)s->field[i]);
        for(int c = 0; t[c] && 8 * c + 8 < cw; c++)
            for(int y = 0; y < 10; y++)
                for(int x = 0; x < 6; x++)
                    if(digits[t[c] - '0'] >> (14 - (y / 2 * 3 + x / 2)) & 1)
                        memset(o + 4 * ((size_t)(y0 + 2 + y) * (size_t)w + (size_t)(x0 + 2 + 8 * c + x)), 0xFF, 4);
    }
    const bool ok = pcfx_headless_write_png(emu, path, o, w, h);
    free(o);
    return ok;
}

void pht_sheet_free(pht_sheet_t* s)
{
    if(!s) return;
    for(unsigned i = 0; i < s->n; i++) free(s->pix[i]);
    free(s);
}

/* ---------------------------------------------------------------- pictures */
static int uint_cmp(const void* a, const void* b) { const unsigned x = *(const unsigned*)a, y = *(const unsigned*)b; return x < y ? -1 : x > y; }

void pht_split_report(FILE* out, const char* name, const pht_picture_t* p, size_t n)
{
    unsigned* v = (unsigned*)malloc((n + 1) * sizeof(*v));
    uint64_t sum = 0;
    size_t worst = 0;
    if(!v) return;
    if(!n) { fprintf(out, "pictures (%s): none complete\n", name); free(v); return; }
    for(size_t i = 0; i < n; i++) { v[i] = p[i].fields; sum += v[i]; if(p[i].fields > p[worst].fields) worst = i; }
    qsort(v, n, sizeof(*v), uint_cmp);
    fprintf(out, "pictures (%s): %zu, fields each: mean %.2f, median %u, 90%% within %u, worst %u from field %llu\n", name, n,
            (double)sum / (double)n, v[n / 2], v[(n - 1) * 9 / 10], p[worst].fields, (unsigned long long)p[worst].field);
    free(v);
}

/* ---------------------------------------------------------------- profile */
#ifdef V810_PROFILE
static uint32_t prof_from, prof_to;
typedef struct { const char* name; v810kt_count_t c; } fn_t;

static void count_add(v810kt_count_t* a, const v810kt_count_t* b)
{
    uint64_t* x = (uint64_t*)a;
    const uint64_t* y = (const uint64_t*)b;
    for(size_t i = 0; i < sizeof(*a) / sizeof(uint64_t); i++) x[i] += y[i];
}
static int fn_name_cmp(const void* a, const void* b) { return strcmp(((const fn_t*)a)->name, ((const fn_t*)b)->name); }
static int fn_cmp(const void* a, const void* b)
{
    const uint64_t x = ((const fn_t*)a)->c.cycles, y = ((const fn_t*)b)->c.cycles;
    return x > y ? -1 : x < y ? 1 : fn_name_cmp(a, b);
}

bool pht_profile_start(uint32_t from, uint32_t to)
{
    prof_from = from; prof_to = to;
    if(v810kt_count_start(from, to)) return true;
    fprintf(stderr, "out of memory for the profile\n");
    return false;
}

void pht_profile_report(FILE* out, unsigned top)
{
    const v810kt_count_t* t = v810kt_counts();
    fn_t* f = NULL;
    size_t n = 0, cap = 0;
    v810kt_count_t all;
    memset(&all, 0, sizeof(all));
    if(!t) return;
    for(uint32_t i = 0; i < V810KT_SLOTS; i++)
    {
        if(!t[i].count) continue;
        const char* name = i == V810KT_SLOTS - 1 ? "(outside RAM)" : pht_function(i * 2);
        if(!name) name = "(no symbol)";
        count_add(&all, &t[i]);
        if(!n || strcmp(f[n - 1].name, name))                   /* functions are contiguous but for a few: merged below */
        {
            if(n == cap)
            {
                fn_t* g = (fn_t*)realloc(f, (cap = cap ? cap * 2 : 256) * sizeof(*f));
                if(!g) { free(f); return; }
                f = g;
            }
            memset(&f[n], 0, sizeof(*f)); f[n++].name = name;
        }
        count_add(&f[n - 1].c, &t[i]);
    }
    if(n)
    {
        size_t m = 0;
        qsort(f, n, sizeof(*f), fn_name_cmp);
        for(size_t i = 1; i < n; i++) if(!strcmp(f[m].name, f[i].name)) count_add(&f[m].c, &f[i].c); else f[++m] = f[i];
        n = m + 1;
        qsort(f, n, sizeof(*f), fn_cmp);
    }
    const uint32_t fields = v810kt_count_fields();
    const double total = all.cycles ? (double)all.cycles : 1.0;
    fprintf(out, "profile: %u fields from %u, %llu cycles, %llu instructions\n", (unsigned)fields, (unsigned)prof_from,
            (unsigned long long)all.cycles, (unsigned long long)all.count);
    fprintf(out, "%-30s %10s %6s %8s %7s %7s %7s %7s %7s %6s %6s %7s %7s %8s\n", "function", "cycles", "%", "fetch", "flag", "ld-addr", "dram",
            "kram-st", "kbus-w", "ld-w", "dramq", "ld-solo", "br-busy", "mul");
#define ROW(nm, d) fprintf(out, "%-30.30s %10llu %6.2f %8llu %7llu %7llu %7llu %7llu %7llu %6llu %6llu %7llu %7llu %8llu\n", nm, \
        (unsigned long long)(d).cycles, 100.0 * (double)(d).cycles / total, (unsigned long long)(d).fetch, (unsigned long long)(d).flag, \
        (unsigned long long)(d).agen, (unsigned long long)(d).dram_pen, (unsigned long long)(d).kram_stall, (unsigned long long)(d).kbus_wait, \
        (unsigned long long)(d).ld_wait, (unsigned long long)(d).dram_queue, (unsigned long long)(d).ld_solo, (unsigned long long)(d).br_busy, (unsigned long long)(d).mul)
    for(size_t i = 0; i < n && i < top; i++) ROW(f[i].name, f[i].c);
    ROW("(all)", all);
#undef ROW
    free(f);
}

bool pht_profile_csv(const char* path)
{
    const v810kt_count_t* t = v810kt_counts();
    FILE* fp = fopen(path, "w");
    if(!fp) { perror(path); return false; }
    fprintf(fp, "pc,count,cycles,fetch,flag,kram_stall,kbus_wait,ld_wait,dram_pen,dram_queue,kram_writes,kbus_writes,ld_solo,agen,br_busy,mul\n");
    for(uint32_t i = 0; t && i < V810KT_SLOTS; i++)
    {
        const v810kt_count_t* c = &t[i];
        if(!c->count) continue;
        fprintf(fp, "%s%06x", i == V810KT_SLOTS - 1 ? "-" : "0x", i == V810KT_SLOTS - 1 ? 0 : (unsigned)i * 2);
        const uint64_t v[] = { c->count, c->cycles, c->fetch, c->flag, c->kram_stall, c->kbus_wait, c->ld_wait, c->dram_pen, c->dram_queue,
                               c->kram_writes, c->kbus_writes, c->ld_solo, c->agen, c->br_busy, c->mul };
        for(size_t k = 0; k < sizeof(v) / sizeof(v[0]); k++) fprintf(fp, ",%llu", (unsigned long long)v[k]);
        fputc('\n', fp);
    }
    if(ferror(fp) | fclose(fp)) { perror(path); return false; }
    return true;
}
#else
bool pht_profile_start(uint32_t from, uint32_t to)
{
    (void)from; (void)to;
    fprintf(stderr, "--profile-*: only in the profiler build (pcfx-headless-prof: Makefile.headless PROFILE=1)\n");
    return false;
}
void pht_profile_report(FILE* out, unsigned top) { (void)out; (void)top; }
bool pht_profile_csv(const char* path) { (void)path; return false; }
#endif
