#include "pcfx_headless.h"
#include "pcfx_game_patches.h"
#include "pcfx_headless_tools.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

struct Command
{
    uint64_t frame;
    bool relative;
    bool clear;
    uint16_t set_mask;
    uint16_t clear_mask;
    bool mouse;              /* MOUSE dx dy [LEFT] [RIGHT]: motion and buttons for the mouse port */
    int32_t dx, dy;
    uint16_t buttons;
};

/* The lines of a command file that wait for the game: done one after another, at most one a field */
struct Step
{
    enum { STEP_WHEN, STEP_AFTER, STEP_UNTIL } kind;
    pht_cond_t cond;         /* WHEN, UNTIL */
    uint64_t delay;          /* AFTER: fields since the step before; UNTIL: fields from one press to the next */
    uint64_t held;           /* UNTIL: fields a press lasts */
    struct Command cmd;
};

struct Script
{
    struct Step* data;
    size_t count, cap, next;
    uint64_t since;          /* the field in which the step before was done */
    bool begun;              /* UNTIL: the first press was made */
    uint64_t press;
};

struct Dump
{
    const char* region;
    const char* path;
};

struct CommandList
{
    struct Command* data;
    size_t count;
    size_t cap;
};

struct DumpList
{
    struct Dump* data;
    size_t count;
    size_t cap;
};

static void usage(const char* argv0)
{
    fprintf(stderr,
        "Usage: %s [options] [game.cue|game.chd|game.toc|game.bin|game.iso|playlist.m3u|program.ex|archive.lzh|raw.pcfxboot]\n"
        "\n"
        "Options:\n"
        "  --bios-dir DIR          Directory or BIOS file; accepts pcfx.rom, pcfxbios.bin, pcfxv101.bin, pcfxga.rom (auto-searches $HOME/.pcfxemu)\n"
        "  --save-dir DIR          Save root directory (default: $HOME/.pcfxemu; SRAM/NVRAM goes in DIR/sram)\n"
        "  --frames N              Run exactly N emulated frames (default: 1)\n"
        "  --commands FILE         Apply controller command list before each matching frame\n"
        "  --clock-word ADDR       The numbers in the command file count this RAM word (how far it has gone up since the run began), not fields\n"
        "  --elf FILE              Take symbol names wherever an address ADDR is wanted: [_]NAME or NUMBER, then +OFFSET, then .b or .h\n"
        "  --stop-when ADDR OP VALUE  Stop after the field in which it holds (== != < <= > >= &); given twice, all must hold.\n"
        "                          --frames is the limit then: exit code 3 when it was not reached (outputs are written all the same)\n"
        "  --print ADDR[:COUNT]    Print COUNT words (.h halfwords, .b bytes) of RAM at the end (repeatable)\n"
        "  --sheet F1,F2,... FILE  The pictures of these fields side by side in one PNG, each with its number\n"
        "  --profile-split ADDR    Pictures in fields, a new one whenever this word changes: mean, median, worst\n"
        "  --split-csv FILE        --profile-split's pictures, a line each\n"
        "  --worst-state FILE      The state at the end of the field in which --profile-split's longest picture began\n"
        "  --profile-top N         Profiler build: cycles and stalls of the N largest functions (names with --elf)\n"
        "  --profile-csv FILE      Profiler build: the same by instruction address (columns of v810sim --csv)\n"
        "  --profile-range A-B     Fields counted by the three above, both included (default: all)\n"
        "  --auto-run              Pulse RUN/START during early boot; useful for PC-FXGA BIOS CD prompts\n"
        "  --swap-disc FRAME FILE  Replace the CD before zero-based FRAME without resetting\n"
        "  --pad BUTTONS           Initial pad state, e.g. START+A or 0x0081\n"
        "  --mouse-port N          Plug a PC-FX mouse into port N (1 or 2) instead of a pad; drive it with MOUSE commands\n"
        "  --no-fxbmp              No FX-BMP in the slot: the external backup memory (/CARD) is absent\n"
        "  --horizontal auto|dots|clock  Output 256/341 dots, or 1024-clock mixed mode (default: auto)\n"
        ""
        "  --analog off|component|svideo  Approximate output bandwidth (default: off, raw exact)\n"
        "  --chroma-filter on|off  Console chroma bandwidth, U/V only (default: off, raw digital colour; on: as a console's video output)\n"
        "  --vdc-phase N           VDC HSYNC phase in mixer ticks, a test override (-64..64, default: 18, as Mednafen and the console)\n"
        "  --ignore-illegal-colors Do not look for colours whose red, green or blue is outside 0..255 (default: reported on stderr;\n"
        "                          an LCD clamps them, CRTs on a console smear them)\n"
        "  --screenshot FILE.png   Save final screenshot as 8-bit RGBA PNG\n"
        "  --y4m FILE.y4m          Capture every executed frame as YUV4MPEG2 C444\n"
        "  --wav FILE.wav          Capture stereo signed 16-bit PCM audio\n"
        "  --frame-csv FILE.csv    Per-emulated-frame video-change diagnostic (no timing changes)\n"
        "  --ram-csv FILE.csv      Log RAM counter words once per emulated field\n"
        "  --ram-word OFFSET       Monitor an offset within console RAM (repeatable; hex accepted)\n"
        "  --frame-csv-rect X,Y,W,H  Analyze a display crop, to exclude overlays/HUD\n"
        "  --dump REGION FILE      Dump memory region: ram, saveram, or state\n"
        "  --state-in FILE         Load emulator state before running frames\n"
        "  --state-out FILE        Save emulator state after running frames\n"
        "  --disable-3d-hardware   Disable optional HuC6273/Aurora 3D chip\n"
        "  --no-seek-audio-delay   Disable TODO-marked PC-FX SEEK/audio command delays\n"
        "  --game-patches-off IDS  Switch off built-in game patches (comma-separated ids, or \"all\")\n"
        "  --list-game-patches     List the built-in game patches and exit\n"
        "  --auto                  Select PC-FX or PC-FXGA from the loaded media (default for frontends)\n"
        "  --pcfxboot              Load the positional file as raw V810 code at RAM $8000 (for .bin cartridge dumps)\n"
        "  --pcfx                  Force standard PC-FX BIOS/startup path only\n"
        "  --pcfxga                Force PC-FXGA BIOS/startup path only\n"
        "\n"
        "Command file format:\n"
        "  # comments are allowed\n"
        "  0 START                 absolute state: START pressed at frame 0\n"
        "  30 NONE                 absolute state: no buttons at frame 30\n"
        "  60 +A +RIGHT            relative: press A and RIGHT\n"
        "  90 -A -RIGHT            relative: release A and RIGHT\n"
        "  120 MOUSE 0 24          the mouse (--mouse-port): move by dx dy counts (y down), no buttons\n"
        "  WHEN ADDR OP VALUE UP   wait until it holds, then the buttons (as above)\n"
        "  +12 NONE                after a WHEN or UNTIL line: 12 fields after the line before\n"
        "  UNTIL ADDR OP VALUE EVERY 90 HOLD 40 B   press B for 40 of every 90 fields until it holds, then release\n"
        "                          WHEN, UNTIL and + lines are done in the order of the file, beside the numbered ones\n"
        "  130 MOUSE 0 0 LEFT      press the left button (LEFT, RIGHT; none listed: released)\n"
        "\n"
        "Button names: A B C X Y Z START SELECT UP DOWN LEFT RIGHT.\n",
        argv0);
}

static void uppercase_copy(char* dst, size_t dst_size, const char* src)
{
    if(!dst_size)
        return;
    size_t i = 0;
    if(src)
    {
        for(; i + 1 < dst_size && src[i]; i++)
            dst[i] = (char)toupper((unsigned char)src[i]);
    }
    dst[i] = 0;
}

static bool path_is_regular_file(const char* path)
{
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void path_join_cli(char* out, size_t out_size, const char* a, const char* b)
{
    size_t alen;
    if(!out || !out_size)
        return;
    if(!a || !a[0])
    {
        snprintf(out, out_size, "%s", b ? b : "");
        return;
    }
    alen = strlen(a);
    if(a[alen - 1] == '/' || a[alen - 1] == '\\')
        snprintf(out, out_size, "%s%s", a, b ? b : "");
    else
        snprintf(out, out_size, "%s/%s", a, b ? b : "");
}

static bool pcfx_bios_exists_cli(const char* dir_or_file)
{
    static const char* names[] = {
        "pcfx.rom", "pcfxbios.bin", "pcfxv101.bin", "pcfx_bios.bin",
        "pcfxga.rom", "pcfxga.bin", "PCFX.ROM", "PCFXBIOS.BIN",
        "PCFXV101.BIN", "PCFXGA.ROM", "PCFXGA.BIN"
    };
    char path[1024];
    if(path_is_regular_file(dir_or_file))
        return true;
    for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        path_join_cli(path, sizeof(path), dir_or_file, names[i]);
        if(path_is_regular_file(path))
            return true;
    }
    return false;
}

static void parent_dir_cli(char* out, size_t out_size, const char* p)
{
    const char* slash;
    if(!out || !out_size)
        return;
    if(!p || !p[0])
    {
        snprintf(out, out_size, ".");
        return;
    }
    slash = strrchr(p, '/');
#ifdef _WIN32
    {
        const char* bslash = strrchr(p, '\\');
        if(!slash || (bslash && bslash > slash))
            slash = bslash;
    }
#endif
    if(!slash)
    {
        snprintf(out, out_size, ".");
        return;
    }
    if(slash == p)
    {
        snprintf(out, out_size, "/");
        return;
    }
    size_t len = (size_t)(slash - p);
    if(len >= out_size) len = out_size - 1;
    memcpy(out, p, len);
    out[len] = 0;
}

static void home_pcfxemu_cli(char* out, size_t out_size)
{
    const char* home = getenv("HOME");
    if(home && home[0])
        path_join_cli(out, out_size, home, ".pcfxemu");
    else
        snprintf(out, out_size, ".pcfxemu");
}

static const char* default_save_root_cli(char* storage, size_t storage_size)
{
    home_pcfxemu_cli(storage, storage_size);
    return storage;
}

static const char* autodetect_bios_dir_cli(const char* requested, const char* game, char* storage, size_t storage_size)
{
    char game_dir[1024];
    char home_dir[1024];
    char home_bios_dir[1024];
    const char* env_bios = getenv("PCFX_BIOS_DIR");

    if(requested && strcmp(requested, "."))
        return requested;
    if(requested && pcfx_bios_exists_cli(requested))
        return requested;
    if(env_bios && env_bios[0] && pcfx_bios_exists_cli(env_bios))
        return env_bios;
    if(game && game[0])
    {
        parent_dir_cli(game_dir, sizeof(game_dir), game);
        if(pcfx_bios_exists_cli(game_dir))
            return snprintf(storage, storage_size, "%s", game_dir), storage;
    }
    home_pcfxemu_cli(home_dir, sizeof(home_dir));
    path_join_cli(home_bios_dir, sizeof(home_bios_dir), home_dir, "bios");
    if(pcfx_bios_exists_cli(home_bios_dir))
        return snprintf(storage, storage_size, "%s", home_bios_dir), storage;
    if(pcfx_bios_exists_cli(home_dir))
        return snprintf(storage, storage_size, "%s", home_dir), storage;
    return requested ? requested : ".";
}

static bool parse_button_atom(const char* token, uint16_t* bit)
{
    char t[64];
    uppercase_copy(t, sizeof(t), token ? token : "");
    if(!strcmp(t, "A")) *bit = PCFX_PAD_A;
    else if(!strcmp(t, "B")) *bit = PCFX_PAD_B;
    else if(!strcmp(t, "C")) *bit = PCFX_PAD_C;
    else if(!strcmp(t, "X")) *bit = PCFX_PAD_X;
    else if(!strcmp(t, "Y")) *bit = PCFX_PAD_Y;
    else if(!strcmp(t, "Z")) *bit = PCFX_PAD_Z;
    else if(!strcmp(t, "SELECT") || !strcmp(t, "SEL")) *bit = PCFX_PAD_SELECT;
    else if(!strcmp(t, "START") || !strcmp(t, "RUN")) *bit = PCFX_PAD_START;
    else if(!strcmp(t, "UP")) *bit = PCFX_PAD_UP;
    else if(!strcmp(t, "RIGHT")) *bit = PCFX_PAD_RIGHT;
    else if(!strcmp(t, "DOWN")) *bit = PCFX_PAD_DOWN;
    else if(!strcmp(t, "LEFT")) *bit = PCFX_PAD_LEFT;
    else return false;
    return true;
}

static bool parse_pad_expr(const char* expr, uint16_t* out)
{
    if(!expr || !out)
        return false;
    char* end = NULL;
    unsigned long numeric = strtoul(expr, &end, 0);
    if(end && *end == 0)
    {
        *out = (uint16_t)numeric;
        return true;
    }

    char buf[512];
    snprintf(buf, sizeof(buf), "%s", expr);
    uint16_t state = 0;
    const char* delims = "+,| \t\r\n";
    for(char* tok = strtok(buf, delims); tok; tok = strtok(NULL, delims))
    {
        uint16_t bit = 0;
        if(!parse_button_atom(tok, &bit))
            return false;
        state |= bit;
    }
    *out = state;
    return true;
}

static bool command_list_push(struct CommandList* list, struct Command cmd)
{
    if(list->count == list->cap)
    {
        size_t ncap = list->cap ? list->cap * 2 : 32;
        struct Command* ndata = (struct Command*)realloc(list->data, ncap * sizeof(*ndata));
        if(!ndata)
            return false;
        list->data = ndata;
        list->cap = ncap;
    }
    list->data[list->count++] = cmd;
    return true;
}

static bool dump_list_push(struct DumpList* list, struct Dump d)
{
    if(list->count == list->cap)
    {
        size_t ncap = list->cap ? list->cap * 2 : 8;
        struct Dump* ndata = (struct Dump*)realloc(list->data, ncap * sizeof(*ndata));
        if(!ndata)
            return false;
        list->data = ndata;
        list->cap = ncap;
    }
    list->data[list->count++] = d;
    return true;
}

static int command_cmp(const void* ap, const void* bp)
{
    const struct Command* a = (const struct Command*)ap;
    const struct Command* b = (const struct Command*)bp;
    if(a->frame < b->frame) return -1;
    if(a->frame > b->frame) return 1;
    return 0;
}

static bool script_push(struct Script* s, struct Step step)
{
    if(s->count == s->cap)
    {
        size_t ncap = s->cap ? s->cap * 2 : 16;
        struct Step* ndata = (struct Step*)realloc(s->data, ncap * sizeof(*ndata));
        if(!ndata)
            return false;
        s->data = ndata;
        s->cap = ncap;
    }
    s->data[s->count++] = step;
    return true;
}

static bool load_commands(const char* path, struct CommandList* commands, struct Script* script)
{
    FILE* fp = fopen(path, "rb");
    if(!fp)
    {
        fprintf(stderr, "Failed to open command file: %s\n", path);
        return false;
    }

    char line[1024];
    unsigned line_no = 0;
    while(fgets(line, sizeof(line), fp))
    {
        line_no++;
        char* hash = strchr(line, '#');
        if(hash) *hash = 0;
        char* tok = strtok(line, " \t\r\n");
        if(!tok)
            continue;
        char* end = NULL;
        struct Step step;
        bool in_script = false;
        uint64_t frame = 0;
        memset(&step, 0, sizeof(step));
        char word[64];
        uppercase_copy(word, sizeof(word), tok);
        if(!strcmp(word, "WHEN") || !strcmp(word, "UNTIL"))
        {
            in_script = true;
            step.kind = word[0] == 'W' ? STEP_WHEN : STEP_UNTIL;
            const char* place = strtok(NULL, " \t\r\n");
            const char* op = strtok(NULL, " \t\r\n");
            const char* value = strtok(NULL, " \t\r\n");
            bool good = pht_cond(place, op, value, &step.cond);
            if(good && step.kind == STEP_UNTIL)
            {
                for(int k = 0; k < 2; k++)
                {
                    char* e = NULL;
                    uppercase_copy(word, sizeof(word), strtok(NULL, " \t\r\n"));
                    const char* n = strtok(NULL, " \t\r\n");
                    uint64_t v = n ? strtoull(n, &e, 0) : 0;
                    good = good && n && !*e && v && !strcmp(word, k ? "HOLD" : "EVERY");
                    if(k) step.held = v; else step.delay = v;
                }
                good = good && step.held < step.delay;
            }
            if(!good)
            {
                fprintf(stderr, "%s:%u: expected WHEN ADDR OP VALUE BUTTONS or UNTIL ADDR OP VALUE EVERY N HOLD M BUTTONS (M < N)\n", path, line_no);
                fclose(fp);
                return false;
            }
            end = tok + strlen(tok);
        }
        else
        {
            frame = strtoull(tok, &end, 0);
            if(tok[0] == '+' && script->count)
            {
                in_script = true;
                step.kind = STEP_AFTER;
                step.delay = frame;
            }
        }
        if(!end || *end)
        {
            fprintf(stderr, "%s:%u: expected frame number\n", path, line_no);
            fclose(fp);
            return false;
        }

        struct Command cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.frame = frame;
        tok = strtok(NULL, " \t\r\n");
        {
            char t[64];
            uppercase_copy(t, sizeof(t), tok ? tok : "");
            if(!strcmp(t, "MOUSE"))
            {
                char* dx = strtok(NULL, " \t\r\n");
                char* dy = strtok(NULL, " \t\r\n");
                char* e1 = NULL;
                char* e2 = NULL;
                cmd.mouse = true;
                if(dx) cmd.dx = (int32_t)strtol(dx, &e1, 0);
                if(dy) cmd.dy = (int32_t)strtol(dy, &e2, 0);
                if(!dx || !dy || *e1 || *e2)
                {
                    fprintf(stderr, "%s:%u: expected MOUSE dx dy [LEFT] [RIGHT]\n", path, line_no);
                    fclose(fp);
                    return false;
                }
                for(char* b = strtok(NULL, " \t\r\n"); b; b = strtok(NULL, " \t\r\n"))
                {
                    uppercase_copy(t, sizeof(t), b);
                    if(!strcmp(t, "LEFT")) cmd.buttons |= 1;
                    else if(!strcmp(t, "RIGHT")) cmd.buttons |= 2;
                    else
                    {
                        fprintf(stderr, "%s:%u: unknown mouse button '%s'\n", path, line_no, b);
                        fclose(fp);
                        return false;
                    }
                }
                step.cmd = cmd;
                if(!(in_script ? script_push(script, step) : command_list_push(commands, cmd)))
                {
                    fprintf(stderr, "out of memory while reading commands\n");
                    fclose(fp);
                    return false;
                }
                continue;
            }
        }
        bool saw_token = false;
        bool saw_relative = false;
        bool saw_absolute = false;
        for(; tok; tok = strtok(NULL, " \t\r\n"))
        {
            saw_token = true;
            char t[64];
            uppercase_copy(t, sizeof(t), tok);
            if(!strcmp(t, "NONE") || !strcmp(t, "CLEAR") || !strcmp(t, "0"))
            {
                cmd.clear = true;
                saw_absolute = true;
                continue;
            }
            char sign = 0;
            if(tok[0] == '+' || tok[0] == '-')
            {
                sign = tok[0];
                tok++;
                saw_relative = true;
            }
            else
                saw_absolute = true;

            uint16_t bit = 0;
            if(!parse_button_atom(tok, &bit))
            {
                uint16_t numeric = 0;
                if(parse_pad_expr(tok, &numeric))
                    bit = numeric;
                else
                {
                    fprintf(stderr, "%s:%u: unknown button '%s'\n", path, line_no, tok);
                    fclose(fp);
                    return false;
                }
            }
            if(sign == '-')
                cmd.clear_mask |= bit;
            else
                cmd.set_mask |= bit;
        }
        if(!saw_token)
        {
            fprintf(stderr, "%s:%u: expected at least one button token\n", path, line_no);
            fclose(fp);
            return false;
        }
        if(saw_relative && saw_absolute && !cmd.clear)
        {
            fprintf(stderr, "%s:%u: do not mix relative and absolute button syntax on one line\n", path, line_no);
            fclose(fp);
            return false;
        }
        cmd.relative = saw_relative && !cmd.clear;
        step.cmd = cmd;
        if(!(in_script ? script_push(script, step) : command_list_push(commands, cmd)))
        {
            fprintf(stderr, "out of memory while reading commands\n");
            fclose(fp);
            return false;
        }
    }
    fclose(fp);
    qsort(commands->data, commands->count, sizeof(commands->data[0]), command_cmp);
    return true;
}

static void apply_command(PCFX_Headless* emu, const struct Command* cmd)
{
    if(cmd->mouse)
    {
        pcfx_headless_set_mouse(emu, cmd->dx, cmd->dy, cmd->buttons);
        return;
    }
    uint16_t state = pcfx_headless_get_pad(emu, 0);
    if(cmd->clear)
        state = 0;
    if(cmd->relative)
    {
        state |= cmd->set_mask;
        state &= (uint16_t)~cmd->clear_mask;
    }
    else
    {
        state = cmd->set_mask;
    }
    pcfx_headless_set_pad(emu, 0, state);
}


/* Before field f: the script's next step, if its time has come */
static void run_script(PCFX_Headless* emu, struct Script* s, uint64_t f)
{
    if(s->next >= s->count)
        return;
    const struct Step* p = &s->data[s->next];
    if(p->kind == STEP_AFTER ? f < s->since + p->delay : p->kind == STEP_WHEN && !pht_cond_holds(emu, &p->cond))
        return;
    if(p->kind == STEP_UNTIL)
    {
        if(!pht_cond_holds(emu, &p->cond))
        {
            if(!s->begun) { s->begun = true; s->press = f; }
            const uint64_t at = (f - s->press) % p->delay;
            if(at == 0) apply_command(emu, &p->cmd);
            else if(at == p->held) pcfx_headless_set_pad(emu, 0, 0);
            return;
        }
        if(s->begun) pcfx_headless_set_pad(emu, 0, 0);
        s->begun = false;
    }
    else
        apply_command(emu, &p->cmd);
    s->since = f;
    s->next++;
}

static bool add_auto_run_commands(struct CommandList* commands)
{
    static const struct { uint64_t frame; uint16_t state; } seq[] = {
        { 30, PCFX_PAD_START }, { 90, 0 },
        { 120, PCFX_PAD_START }, { 180, 0 },
        { 300, PCFX_PAD_START }, { 360, 0 },
        { 600, PCFX_PAD_START }, { 660, 0 }
    };
    for(size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++)
    {
        struct Command cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.frame = seq[i].frame;
        cmd.set_mask = seq[i].state;
        if(seq[i].state == 0)
            cmd.clear = true;
        if(!command_list_push(commands, cmd))
            return false;
    }
    return true;
}

static const char* need_arg(int* i, int argc, char** argv, const char* opt)
{
    if(*i + 1 >= argc)
    {
        fprintf(stderr, "%s requires an argument\n", opt);
        exit(2);
    }
    (*i)++;
    return argv[*i];
}

/* Video cadence instrumentation is deliberately frontend-only: it does not
 * alter V810 clocks, TETSU frame pacing, or the rendered framebuffer. */
struct FrameDiagnostic
{
    FILE* output;
    uint8_t* previous;
    size_t previous_capacity;
    int prev_w, prev_h, prev_bpp;
    uint64_t frame_count;
    int x,y,w,h;
};

static int frame_diagnostic_write(struct FrameDiagnostic* d, PCFX_Headless* emu,
                                  uint64_t frame)
{
    int w=0,h=0,pitch=0,format=0,bpp=0;
    const uint8_t* pixels = (const uint8_t*)pcfx_headless_get_pixels(emu,&w,&h,&pitch,&format,&bpp);
    if(!pixels || w < 1 || h < 1 || pitch < w || (bpp != 2 && bpp != 4))
        return 0;
    int x0=d->x, y0=d->y, x1=w, y1=h;
    if(d->w > 0 && d->h > 0)
    {
        x1=x0+d->w;
        y1=y0+d->h;
    }
    if(x0 < 0) x0=0;
    if(y0 < 0) y0=0;
    if(x0 >= w || y0 >= h) return 0;
    if(x1 > w) x1=w;
    if(y1 > h) y1=h;
    if(x1 <= x0 || y1 <= y0) return 0;
    size_t row_bytes=(size_t)(x1-x0)*(size_t)bpp;
    size_t capacity=row_bytes*(size_t)(y1-y0);
    if(capacity > d->previous_capacity)
    {
        uint8_t* temp=(uint8_t*)realloc(d->previous, capacity);
        if(!temp) return 0;
        d->previous=temp;
        d->previous_capacity=capacity;
    }
    int comparable=(d->frame_count && d->prev_w==(x1-x0) &&
                    d->prev_h==(y1-y0) && d->prev_bpp==bpp);
    uint64_t hash=UINT64_C(14695981039346656037);
    size_t changed=0;
    for(int y=y0; y<y1; y++)
    {
        const uint8_t* src=pixels+((size_t)y*(size_t)pitch+(size_t)x0)*(size_t)bpp;
        uint8_t* dst=d->previous+(size_t)(y-y0)*row_bytes;
        for(size_t i=0;i<row_bytes;i++)
        {
            hash ^= src[i];
            hash *= UINT64_C(1099511628211);
        }
        for(size_t x=0;x<row_bytes;x+=(size_t)bpp)
        {
            int different=0;
            for(int k=0;k<bpp;k++)
                different |= (comparable && src[x+k] != dst[x+k]);
            changed += different;
        }
        memcpy(dst,src,row_bytes);
    }
    d->prev_w=x1-x0;
    d->prev_h=y1-y0;
    d->prev_bpp=bpp;
    d->frame_count++;
    return fprintf(d->output,"%llu,%d,%d,%zu,%016llx\n",
        (unsigned long long)frame, x1-x0, y1-y0, changed,
        (unsigned long long)hash) >= 0;
}

struct IllegalReport
{
    uint64_t frames, pixels;
    uint64_t worst_frame;
    PCFX_HeadlessIllegalFrame worst;
};

static void print_illegal_color(const PCFX_HeadlessIllegalColor* c)
{
    fprintf(stderr, "Y %02X U %02X V %02X", (unsigned)(c->yuv >> 16) & 0xFF, (unsigned)(c->yuv >> 8) & 0xFF, (unsigned)c->yuv & 0xFF);
    if(!(c->yuv & 0x0F0F)) /* what a palette entry can say */
        fprintf(stderr, " (palette word %04X)", (unsigned)((c->yuv >> 8 & 0xFFF0) | (c->yuv >> 4 & 0xF)));
    fprintf(stderr, " = R %d G %d B %d, %d outside 0..255", c->r, c->g, c->b, c->excess);
}

static void illegal_report_frame(struct IllegalReport* r, PCFX_Headless* emu, uint64_t frame)
{
    PCFX_HeadlessIllegalFrame f;
    pcfx_headless_take_illegal_colors(emu, &f);
    if(!f.pixels)
        return;
    if(!r->frames)
        fprintf(stderr, "WARNING : ILLEGAL COLORS ON SCREEN, CRTS MAY SMEAR THEM (first at frame %llu; summary at the end; --ignore-illegal-colors silences this)\n",
                (unsigned long long)frame);
    r->frames++;
    r->pixels += f.pixels;
    if(f.worst.excess > r->worst.worst.excess)
    {
        r->worst = f;
        r->worst_frame = frame;
    }
}

static void illegal_report_print(const struct IllegalReport* r, PCFX_Headless* emu)
{
    PCFX_HeadlessIllegalColor top[8];
    size_t all;
    if(!r->frames)
        return;
    all = pcfx_headless_top_illegal_colors(emu, top, 8);
    fprintf(stderr, "Illegal colors: %zu, in %llu frames, %llu pixels\n  worst: ", all,
            (unsigned long long)r->frames, (unsigned long long)r->pixels);
    print_illegal_color(&r->worst.worst);
    fprintf(stderr, "; frame %llu, x %u of %u, line %u, %s\n  most shown:\n", (unsigned long long)r->worst_frame,
            r->worst.x, r->worst.width, r->worst.line, r->worst.layer);
    for(size_t i = 0; i < all && i < 8; i++)
    {
        fprintf(stderr, "    ");
        print_illegal_color(&top[i]);
        fprintf(stderr, ", %llu pixels\n", (unsigned long long)top[i].pixels);
    }
}

int main(int argc, char** argv)
{
    bool illegal_colors = true;
    struct IllegalReport illegal = {0};
    const char* bios_dir = ".";
    bool bios_dir_explicit = false;
    const char* save_dir = NULL;
    const char* screenshot = NULL;
    const char* y4m = NULL;
    const char* wav = NULL;
    const char* frame_csv = NULL;
    const char* ram_csv = NULL;
    pht_place_t ram_places[16];
    const char* elf = NULL;
    pht_place_t clock_word;
    bool have_clock = false;
    pht_cond_t stop[8];
    size_t stops = 0;
    const char* prints[32];
    size_t print_count = 0;
    pht_sheet_t* sheet = NULL;
    const char* sheet_path = NULL;
    pht_place_t split;
    bool have_split = false;
    const char* split_csv = NULL;
    const char* worst_state = NULL;
    unsigned profile_top = 0;
    const char* profile_csv = NULL;
    uint32_t range_from = 0, range_to = UINT32_MAX - 1;
    pht_picture_t* pictures = NULL;
    size_t picture_count = 0, picture_cap = 0;
    char pending_state[1100] = "";
    size_t ram_offset_count = 0;
    FILE* ram_output = NULL;
    struct FrameDiagnostic diagnostic = {0};
    const char* state_in = NULL;
    const char* state_out = NULL;
    const char* command_file = NULL;
    int mouse_port = 0;
    int fxbmp = 1;
    const char* game = NULL;
    uint64_t frames = 1;
    int horizontal_width_mode = PCFX_OUTPUT_AUTO;
    int analog_mode = 0;
    int chroma_filter = 0;
    int vdc_phase = 18;
    uint16_t initial_pad = 0;
    bool have_initial_pad = false;
    bool auto_run = false;
    const char* swap_path = NULL;
    uint64_t swap_frame = 0;
    bool disable_3d_hardware = false;
    bool disable_seek_audio_delay = false;
    bool pcfxboot = false;
    int bios_mode = 0;
    int hle_bios = 0; /* 0 = auto fallback, 1 = force HLE, 2 = real only */
    struct DumpList dumps;
    memset(&dumps, 0, sizeof(dumps));

    /* names in the other options need it, so it comes first whatever the order */
    for(int i = 1; i + 1 < argc; i++)
        if(!strcmp(argv[i], "--elf") && !pht_elf_load(argv[i + 1]))
            return 2;

    for(int i = 1; i < argc; i++)
    {
        const char* a = argv[i];
        if(!strcmp(a, "--help") || !strcmp(a, "-h"))
        {
            usage(argv[0]);
            free(dumps.data);
            return 0;
        }
        else if(!strcmp(a, "--bios-dir"))
        {
            bios_dir = need_arg(&i, argc, argv, a);
            bios_dir_explicit = true;
        }
        else if(!strcmp(a, "--hle-bios")) hle_bios = 1;
        else if(!strcmp(a, "--no-hle-bios")) hle_bios = 2;
        else if(!strcmp(a, "--save-dir")) save_dir = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--horizontal"))
        {
            const char* value = need_arg(&i, argc, argv, a);
            if(!strcmp(value, "auto")) horizontal_width_mode = PCFX_OUTPUT_AUTO;
            else if(!strcmp(value, "dots")) horizontal_width_mode = PCFX_OUTPUT_DOTS;
            else if(!strcmp(value, "clock") || !strcmp(value, "1024")) horizontal_width_mode = PCFX_OUTPUT_CLOCK;
            else { fprintf(stderr, "Invalid --horizontal: %s\n", value); return 2; }
        }
        else if(!strcmp(a, "--analog"))
        {
            const char* v = need_arg(&i,argc,argv,a);
            if(!strcmp(v,"off")) analog_mode=0;
            else if(!strcmp(v,"component")) analog_mode=1;
            else if(!strcmp(v,"svideo")) analog_mode=2;
            else { fprintf(stderr,"Invalid analog mode: %s\n",v); return 2; }
        }
        else if(!strcmp(a, "--chroma-filter"))
        {
            const char* v = need_arg(&i,argc,argv,a);
            if(!strcmp(v,"on")) chroma_filter=1;
            else if(!strcmp(v,"off")) chroma_filter=0;
            else { fprintf(stderr,"Invalid --chroma-filter: %s\n",v); return 2; }
        }
        else if(!strcmp(a,"--vdc-phase"))
        {
            const char* v = need_arg(&i,argc,argv,a);
            char* end=NULL;
            long t=strtol(v,&end,10);
            if(!end || *end || t < -64 || t > 64) { fprintf(stderr,"--vdc-phase must be -64..64 ticks\n"); return 2; }
            vdc_phase=(int)t;
        }
        else if(!strcmp(a, "--frames")) frames = strtoull(need_arg(&i, argc, argv, a), NULL, 0);
        else if(!strcmp(a, "--commands")) command_file = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--swap-disc"))
        {
            const char* frame = need_arg(&i, argc, argv, a);
            char* end;
            errno = 0;
            swap_frame = strtoull(frame, &end, 10);
            if(swap_path || !isdigit((unsigned char)*frame) || *end || errno == ERANGE)
            {
                fprintf(stderr, "Expected one --swap-disc FRAME FILE with a decimal frame number\n");
                free(dumps.data);
                return 2;
            }
            swap_path = need_arg(&i, argc, argv, a);
        }
        else if(!strcmp(a, "--auto-run")) auto_run = true;
        else if(!strcmp(a, "--screenshot")) screenshot = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--y4m")) y4m = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--wav")) wav = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--frame-csv")) frame_csv = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--ram-csv")) ram_csv = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--ram-word"))
        {
            const char* val = need_arg(&i, argc, argv, a);
            if(ram_offset_count >= 16 || !pht_place(val, &ram_places[ram_offset_count]))
            { fprintf(stderr,"Invalid --ram-word offset: %s\n", val); return 2; }
            ram_offset_count++;
        }
        else if(!strcmp(a, "--elf")) elf = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--clock-word"))
        {
            if(!pht_place(need_arg(&i, argc, argv, a), &clock_word)) return 2;
            have_clock = true;
        }
        else if(!strcmp(a, "--stop-when"))
        {
            const char* place = need_arg(&i, argc, argv, a);
            const char* op = need_arg(&i, argc, argv, a);
            const char* value = need_arg(&i, argc, argv, a);
            if(stops == sizeof(stop) / sizeof(stop[0]) || !pht_cond(place, op, value, &stop[stops])) return 2;
            stops++;
        }
        else if(!strcmp(a, "--print"))
        {
            const char* what = need_arg(&i, argc, argv, a);
            if(print_count == sizeof(prints) / sizeof(prints[0]) || !pht_print(NULL, what, NULL)) return 2;
            prints[print_count++] = what;
        }
        else if(!strcmp(a, "--sheet"))
        {
            pht_sheet_free(sheet);
            if(!(sheet = pht_sheet_new(need_arg(&i, argc, argv, a)))) return 2;
            sheet_path = need_arg(&i, argc, argv, a);
        }
        else if(!strcmp(a, "--profile-split"))
        {
            if(!pht_place(need_arg(&i, argc, argv, a), &split)) return 2;
            have_split = true;
        }
        else if(!strcmp(a, "--split-csv")) split_csv = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--worst-state")) worst_state = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--profile-top")) profile_top = (unsigned)strtoul(need_arg(&i, argc, argv, a), NULL, 0);
        else if(!strcmp(a, "--profile-csv")) profile_csv = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--profile-range"))
        {
            const char* r = need_arg(&i, argc, argv, a);
            char tail;
            if(sscanf(r, "%u-%u%c", &range_from, &range_to, &tail) != 2 || range_to < range_from || range_to == UINT32_MAX)
            { fprintf(stderr, "Invalid --profile-range (A-B, fields): %s\n", r); return 2; }
        }

        else if(!strcmp(a, "--frame-csv-rect"))
        {
            const char* rect=need_arg(&i,argc,argv,a);
            char tail;
            if(sscanf(rect,"%d,%d,%d,%d%c", &diagnostic.x,&diagnostic.y,
                      &diagnostic.w,&diagnostic.h,&tail)!=4 ||
               diagnostic.x<0 || diagnostic.y<0 || diagnostic.w<1 || diagnostic.h<1)
            { fprintf(stderr,"Invalid --frame-csv-rect; use X,Y,W,H with positive W,H\n"); return 2; }
        }
        else if(!strcmp(a, "--state-in")) state_in = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--state-out")) state_out = need_arg(&i, argc, argv, a);
        else if(!strcmp(a, "--disable-3d-hardware")) disable_3d_hardware = true;
        else if(!strcmp(a, "--no-seek-audio-delay")) disable_seek_audio_delay = true;
        else if(!strcmp(a, "--game-patches-off"))
        {
            const char* ids = need_arg(&i, argc, argv, a);
            if(!strcmp(ids, "all")) PCFX_GamePatchSetEnabledMask(0);
            else PCFX_GamePatchSetDisabledList(ids);
        }
        else if(!strcmp(a, "--list-game-patches"))
        {
            for(unsigned k = 0; k < PCFX_GamePatchCount(); k++)
            {
                const PCFXGamePatchInfo* gp = PCFX_GamePatchGetInfo(k);
                printf("%s\t%s: %s\n    %s\n", gp->id, gp->game, gp->name, gp->description);
            }
            return 0;
        }
        else if(!strcmp(a, "--seek-audio-delay")) disable_seek_audio_delay = false;
        else if(!strcmp(a, "--auto")) bios_mode = 2;
        else if(!strcmp(a, "--pcfx")) bios_mode = 0;
        else if(!strcmp(a, "--pcfxga")) bios_mode = 1;
        else if(!strcmp(a, "--pcfxboot")) pcfxboot = true;
        else if(!strcmp(a, "--no-fxbmp")) fxbmp = 0;
        else if(!strcmp(a, "--ignore-illegal-colors")) illegal_colors = false;
        else if(!strcmp(a, "--mouse-port"))
        {
            mouse_port = atoi(need_arg(&i, argc, argv, a));
            if(mouse_port != 1 && mouse_port != 2)
            {
                fprintf(stderr, "--mouse-port: 1 or 2\n");
                free(dumps.data);
                return 2;
            }
        }
        else if(!strcmp(a, "--pad"))
        {
            if(!parse_pad_expr(need_arg(&i, argc, argv, a), &initial_pad))
            {
                fprintf(stderr, "invalid --pad expression\n");
                free(dumps.data);
                return 2;
            }
            have_initial_pad = true;
        }
        else if(!strcmp(a, "--dump"))
        {
            struct Dump d;
            d.region = need_arg(&i, argc, argv, a);
            d.path = need_arg(&i, argc, argv, a);
            if(!dump_list_push(&dumps, d))
            {
                fprintf(stderr, "out of memory while adding dump request\n");
                free(dumps.data);
                return 2;
            }
        }
        else if(a[0] == '-')
        {
            fprintf(stderr, "Unknown option: %s\n", a);
            usage(argv[0]);
            free(dumps.data);
            return 2;
        }
        else if(!game)
            game = a;
        else
        {
            fprintf(stderr, "Unexpected positional argument: %s\n", a);
            free(dumps.data);
            return 2;
        }
    }

    if(swap_path && swap_frame >= frames)
    {
        fprintf(stderr, "Disc swap frame must precede --frames\n");
        free(dumps.data);
        return 2;
    }
    if((split_csv || worst_state) && !have_split)
    {
        fprintf(stderr, "--split-csv and --worst-state need --profile-split\n");
        return 2;
    }
    if((profile_top || profile_csv) && !pht_profile_start(range_from, range_to))
        return 2;
    struct Script script;
    memset(&script, 0, sizeof(script));
    struct CommandList commands;
    memset(&commands, 0, sizeof(commands));
    if(command_file && !load_commands(command_file, &commands, &script))
    {
        free(dumps.data);
        free(commands.data);
        return 2;
    }
    if(auto_run && !add_auto_run_commands(&commands))
    {
        fprintf(stderr, "out of memory while adding auto-run commands\n");
        free(dumps.data);
        free(commands.data);
        return 2;
    }
    if(commands.count)
        qsort(commands.data, commands.count, sizeof(commands.data[0]), command_cmp);

    char autodetected_bios_dir[1024];
    char default_save_root[1024];
    autodetected_bios_dir[0] = 0;
    default_save_root[0] = 0;
    if(!bios_dir_explicit)
        bios_dir = autodetect_bios_dir_cli(bios_dir, game, autodetected_bios_dir, sizeof(autodetected_bios_dir));
    if(!save_dir)
        save_dir = default_save_root_cli(default_save_root, sizeof(default_save_root));

    PCFX_HeadlessConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bios_dir = bios_dir;
    cfg.save_dir = save_dir;
    cfg.sound_rate = 44100;
    cfg.disable_3d_hardware = disable_3d_hardware ? 1 : 0;
    cfg.prefer_fxga_bios = bios_mode;
    cfg.hle_bios = hle_bios;
    cfg.disable_seek_audio_delay = disable_seek_audio_delay ? 1 : 0;
    PCFX_Headless* emu = pcfx_headless_create(&cfg);
    if(!emu)
    {
        fprintf(stderr, "Failed to create headless emulator; another instance may already be active.\n");
        free(dumps.data);
        free(commands.data);
        return 1;
    }

    pcfx_headless_set_fxbmp(emu, fxbmp);
    if(mouse_port)
        pcfx_headless_set_controller_type_port(emu, (unsigned)(mouse_port - 1), 1);
    pcfx_headless_set_horizontal_width_mode(emu, horizontal_width_mode);
    pcfx_headless_set_analog_mode(emu, analog_mode);
    pcfx_headless_set_chroma_filter(emu, chroma_filter);
    pcfx_headless_set_vdc_phase(emu, vdc_phase);
    if(illegal_colors && !pcfx_headless_set_illegal_color_check(emu, 1))
    {
        fprintf(stderr, "Out of memory: illegal colors are not looked for\n");
        illegal_colors = false;
    }
    int status = 1;
    size_t next_cmd = 0;
    if(!(pcfxboot ? pcfx_headless_load_pcfxboot(emu, game) : pcfx_headless_load_cd(emu, game)))
    {
        fprintf(stderr, "Load failed: %s\n", pcfx_headless_last_error(emu));
        fprintf(stderr, "BIOS path in use: %s\n", bios_dir ? bios_dir : ".");
        fprintf(stderr, "Accepted standard PC-FX BIOS names: pcfx.rom, pcfxbios.bin, pcfxv101.bin, pcfx_bios.bin\n");
        fprintf(stderr, "Put a BIOS in ~/.pcfxemu or ~/.pcfxemu/bios, set PCFX_BIOS_DIR, or run with --bios-dir /path/to/bios-dir-or-file.\n");
        goto out;
    }

    if(have_initial_pad)
        pcfx_headless_set_pad(emu, 0, initial_pad);
    if(state_in && !pcfx_headless_load_state(emu, state_in))
    {
        fprintf(stderr, "State load failed: %s\n", pcfx_headless_last_error(emu));
        goto out;
    }
    if(y4m && !pcfx_headless_open_y4m(emu, y4m))
    {
        fprintf(stderr, "Y4M open failed: %s\n", pcfx_headless_last_error(emu));
        goto out;
    }
    if(wav && !pcfx_headless_open_wav(emu, wav))
    {
        fprintf(stderr, "WAV open failed: %s\n", pcfx_headless_last_error(emu));
        goto out;
    }

    if(frame_csv)
    {
        diagnostic.output = fopen(frame_csv,"w");
        if(!diagnostic.output) { perror(frame_csv); goto out; }
        if(fputs("frame,region_width,region_height,changed_pixels,fnv64\n", diagnostic.output)<0)
            goto out;
    }

    if(ram_csv)
    {
        if(!ram_offset_count) { fprintf(stderr,"--ram-csv requires --ram-word\n"); goto out; }
        ram_output=fopen(ram_csv,"w");
        if(!ram_output) { perror(ram_csv); goto out; }
        fputs("frame",ram_output);
        for(size_t j=0;j<ram_offset_count;j++) { if(elf) fprintf(ram_output,",%s",ram_places[j].name); else fprintf(ram_output,",ram_0x%x",(unsigned)ram_places[j].addr); }
        fputc('\n',ram_output);
    }

    uint32_t clock_start = 0, split_value = 0;
    uint64_t split_field = 0;
    unsigned split_worst = 0;
    bool split_open = false, stopped = false;
    if(have_clock && !pht_read(emu, &clock_word, &clock_start))
        goto out;
    if(worst_state)
    {
        snprintf(pending_state, sizeof(pending_state), "%s.next", worst_state);
        remove(worst_state);
    }
    for(uint64_t f = 0; f < frames && !stopped; f++)
    {
        if(swap_path && f == swap_frame && !pcfx_headless_swap_disc(emu, swap_path))
        {
            fprintf(stderr, "Disc swap failed at frame %llu: %s\n", (unsigned long long)f, pcfx_headless_last_error(emu));
            goto out;
        }
        if(have_clock)
        {
            /* the word may skip numbers: of the lines passed, those of one number a field, so that no press is lost */
            uint32_t now = 0;
            pht_read(emu, &clock_word, &now);
            now -= clock_start;
            const uint64_t due = next_cmd < commands.count ? commands.data[next_cmd].frame : 0;
            while(next_cmd < commands.count && commands.data[next_cmd].frame == due && due <= now)
                apply_command(emu, &commands.data[next_cmd++]);
        }
        else
            while(next_cmd < commands.count && commands.data[next_cmd].frame == f)
                apply_command(emu, &commands.data[next_cmd++]);
        run_script(emu, &script, f);
        if(!pcfx_headless_run_frame(emu))
        {
            fprintf(stderr, "Run failed at frame %llu: %s\n", (unsigned long long)f, pcfx_headless_last_error(emu));
            goto out;
        }
        if(illegal_colors)
            illegal_report_frame(&illegal, emu, f);
        if(ram_output)
        {
            fprintf(ram_output,"%llu",(unsigned long long)f);
            for(size_t j=0;j<ram_offset_count;j++)
            {
                uint32_t value=0;
                if(!pht_read(emu,&ram_places[j],&value))
                { fprintf(stderr,"Invalid RAM word read at 0x%x\n",(unsigned)ram_places[j].addr); goto out; }
                fprintf(ram_output,",%u",(unsigned)value);
            }
            fputc('\n',ram_output);
        }
        if(diagnostic.output && !frame_diagnostic_write(&diagnostic,emu,f))
        {
            fprintf(stderr,"Frame diagnostic failed at frame %llu\n", (unsigned long long)f);
            goto out;
        }
        if(sheet && !pht_sheet_field(sheet, emu, f))
        {
            fprintf(stderr, "out of memory for --sheet\n");
            goto out;
        }
        if(have_split && f >= range_from && f <= range_to)
        {
            uint32_t v = 0;
            pht_read(emu, &split, &v);
            if(f == range_from)
                split_value = v;                  /* the picture under way is not whole */
            else if(v != split_value)
            {
                split_value = v;
                if(split_open)
                {
                    if(picture_count == picture_cap)
                    {
                        picture_cap = picture_cap ? picture_cap * 2 : 256;
                        pht_picture_t* np = (pht_picture_t*)realloc(pictures, picture_cap * sizeof(*np));
                        if(!np) { fprintf(stderr, "out of memory for --profile-split\n"); goto out; }
                        pictures = np;
                    }
                    const unsigned n = (unsigned)(f - split_field);
                    pictures[picture_count].field = split_field;
                    pictures[picture_count++].fields = n;
                    if(worst_state && n > split_worst && rename(pending_state, worst_state)) { perror(worst_state); goto out; }
                    if(n > split_worst) split_worst = n;
                }
                split_open = true;
                split_field = f;
                if(worst_state && !pcfx_headless_save_state(emu, pending_state))
                {
                    fprintf(stderr, "State save failed: %s\n", pcfx_headless_last_error(emu));
                    goto out;
                }
            }
        }
        if(stops)
        {
            stopped = true;
            for(size_t j = 0; j < stops; j++) stopped = stopped && pht_cond_holds(emu, &stop[j]);
        }
    }

    if(screenshot && !pcfx_headless_save_screenshot_png(emu, screenshot))
    {
        fprintf(stderr, "Screenshot failed: %s\n", pcfx_headless_last_error(emu));
        goto out;
    }
    for(size_t di = 0; di < dumps.count; di++)
    {
        const struct Dump* d = &dumps.data[di];
        if(!pcfx_headless_dump_memory(emu, d->region, d->path))
        {
            fprintf(stderr, "Dump failed: %s\n", pcfx_headless_last_error(emu));
            goto out;
        }
    }
    if(state_out && !pcfx_headless_save_state(emu, state_out))
    {
        fprintf(stderr, "State save failed: %s\n", pcfx_headless_last_error(emu));
        goto out;
    }

    if(sheet && !pht_sheet_write(sheet, emu, sheet_path))
    {
        fprintf(stderr, "Sheet failed: %s\n", pcfx_headless_last_error(emu));
        goto out;
    }
    for(size_t j = 0; j < print_count; j++)
        pht_print(emu, prints[j], stdout);
    if(have_split)
        pht_split_report(stdout, split.name, pictures, picture_count);
    if(split_csv)
    {
        FILE* fp = fopen(split_csv, "w");
        if(!fp) { perror(split_csv); goto out; }
        fprintf(fp, "field,fields\n");
        for(size_t j = 0; j < picture_count; j++) fprintf(fp, "%llu,%u\n", (unsigned long long)pictures[j].field, pictures[j].fields);
        fclose(fp);
    }
    if(profile_top)
        pht_profile_report(stdout, profile_top);
    if(profile_csv && !pht_profile_csv(profile_csv))
        goto out;

    pcfx_headless_close_y4m(emu);
    pcfx_headless_close_wav(emu);
    fprintf(stdout, "ran_frames=%llu audio_frames=%llu final_pad=0x%04x video_backend=%s huc6273=%s\n",
            (unsigned long long)pcfx_headless_frame_count(emu),
            (unsigned long long)pcfx_headless_audio_frame_count(emu),
            pcfx_headless_get_pad(emu, 0),
            pcfx_headless_using_fast_video(emu) ? "fast" : "upstream",
            pcfx_headless_3d_hardware_enabled(emu) ? "enabled" : "disabled");
    status = 0;
    if(stops && !stopped)
    {
        fprintf(stderr, "--stop-when: not reached in %llu fields\n", (unsigned long long)frames);
        status = 3;
    }
    if(script.next < script.count)
        fprintf(stderr, "commands: %zu of %zu WHEN / UNTIL / + lines not done\n", script.count - script.next, script.count);

out:
    illegal_report_print(&illegal, emu);
    if(pending_state[0]) remove(pending_state);
    pht_sheet_free(sheet);
    free(pictures);
    free(script.data);
    pht_free();
    if(ram_output) fclose(ram_output);
    if(diagnostic.output) fclose(diagnostic.output);
    free(diagnostic.previous);
    pcfx_headless_destroy(emu);
    free(dumps.data);
    free(commands.data);
    return status;
}
