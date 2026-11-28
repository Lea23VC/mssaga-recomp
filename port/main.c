/*
 * MS Saga: A New Dawn, native: entry point.
 *
 *     mssaga [SLUS_212.70] [--iso game.iso | --game game.iso] [--data dir] [-q | -v | -vv] [--trace]
 *            [--widescreen on|off] [--window full|WxH] [--vsync on|off] [--discord on|off]
 *            [--shot 300,600,...] [--press "1100:CROSS,..."]
 *
 * --data dir: everything the port writes (memory card, settings, the copied executable, log, caches) goes in dir
 * instead of the usual per-user folder (RecompLauncher passes its {data}). --widescreen, --window, --vsync and
 * --discord set MSSAGA_WIDESCREEN, MSSAGA_WINDOW, MSSAGA_VSYNC and MSSAGA_DISCORD for this run. --game is --iso by its standard name.
 *     mssaga --gen-vu dir       (the build) the game's VU1 programs as C into dir, then exit
 *
 * Loads the executable into guest RAM (its code is the recompiled C linked into this program; the image is still
 * needed for its data, and because the SN DLL loader patches instructions in it), and runs the main thread from
 * the ELF entry point on a thread of its own; this thread shows the picture (port/gs/display.c), or with --shot
 * saves the pictures at those vertical blanks (build/shot_N.ppm) without a window. MSSAGA_GS=sw draws with the
 * software GS instead of Vulkan.
 *
 * Finding the files (so a double-click works): the executable from the command line, else disc/SLUS_212.70 in the
 * current folder, next to the program, or one folder up (build/mssaga in the repository). The disc image from --iso,
 * else $MSSAGA_ISO, else the one chosen last time (iso.txt in the settings folder), else disc/game.iso in those
 * same places, else a file picker asks for it (and the choice is kept in iso.txt). With no disc/SLUS_212.70, the
 * executable is copied out of the disc image into the settings folder. A start-up error is also shown
 * in a message box: started from Windows' Explorer, the console window closes at once.
 *
 * Windows: the program has no console window of its own (-mwindows). Started from a command prompt it writes its
 * log there; otherwise into mssaga.log in the settings folder (%APPDATA%\mssaga).
 *
 * Structure from SaintSeiyaRecomp's port/main.c (MIT, Copyright (c) 2026 Matheus Nunes Pereira;
 * licenses/SaintSeiyaRecomp-MIT.txt).
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "r5900.h"
#include "runtime.h"
#include "kernel.h"
#include "platform.h"
#include "discord.h"

extern const FuncEntry game_functab[];    /* build/recomp/functab.c */
extern const int game_functab_count;
extern const FuncEntry *rt_functab;       /* runtime/cpu.c */
extern int rt_functab_count;

int cdvd_open(const char *path);          /* hle/cdvd.c */
int display_window(void);                 /* gs/display.c */
int display_shots(const int *at, int n);
void display_set_presses(const char *spec);
void prof_start(void);                    /* runtime/prof.c */
void perf_calibrate(void);
int vu_jit_generate(const char *dir);     /* gs/vu_jit.c */

static u32 entry;

static void set_env(const char *name, const char *value) {   /* for this run (and the threads it starts) */
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

/* --widescreen on / off, --vsync on / off: 1 or 0, else -1 */
static int on_off(const char *v) { return !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -1; }

/* No disc/SLUS_212.70 next to the program (a Windows folder carries nothing from the game): the executable is
 * copied out of the disc image once, into the settings folder. 1 if path names it. */
int cdvd_find(const char *path, u32 *lsn, u32 *size);
int cdvd_read(u32 lsn, u32 count, u8 *out);
static int extract_elf(char *path, size_t n) {
    char dir[1024];
    platform_data_dir(dir, sizeof dir);
    snprintf(path, n, "%s/SLUS_212.70", dir);
    u32 lsn, size;
    if (!cdvd_find("\\SLUS_212.70;1", &lsn, &size) || size < 0x1000 || size > (32u << 20)) return 0;
    FILE *f = fopen(path, "rb");
    if (f) {                                      /* there already, the same size: keep it */
        fseek(f, 0, SEEK_END);
        long have = ftell(f);
        fclose(f);
        if (have == (long)size) return 1;
    }
    u8 *buf = malloc((size + 2047) & ~2047u);
    int ok = buf && !cdvd_read(lsn, (size + 2047) / 2048, buf) && (f = fopen(path, "wb")) != NULL;
    if (ok) {
        ok = fwrite(buf, 1, size, f) == size;
        fclose(f);
    }
    free(buf);
    if (ok) rt_log("main", "SLUS_212.70 copied from the disc image to %s", path);
    return ok;
}

#ifdef _WIN32
#include <windows.h>
static void win_log_setup(void) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {       /* started from a command prompt: log there */
        freopen("CONOUT$", "w", stderr);
        freopen("CONOUT$", "w", stdout);
        return;
    }
    char dir[1024], path[1100];
    platform_data_dir(dir, sizeof dir);
    snprintf(path, sizeof path, "%s/mssaga.log", dir);
    if (freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);   /* unbuffered: nothing lost in a crash */
}
#endif

#ifdef MSSAGA_LINUX_RELEASE
#include <unistd.h>
/* the Linux release (build-linux.sh): started from a file manager or a launcher, not a terminal, the log goes to
   mssaga.log in the settings folder, as on Windows */
static void linux_log_setup(void) {
    if (isatty(2)) return;
    char dir[1024], path[1100];
    platform_data_dir(dir, sizeof dir);
    snprintf(path, sizeof path, "%s/mssaga.log", dir);
    if (freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
    dup2(2, 1);
    setvbuf(stdout, NULL, _IOLBF, 0);
}
#endif

static void *game_main(void *arg) {
    (void)arg;
    kernel_init();
    kernel_run(entry);
    return NULL;
}

/* A start-up error: on stderr, and in a message box (a double-clicked program's console closes at once). */
static int fail(const char *fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", msg);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "MS Saga: A New Dawn", msg, NULL);
    return 1;
}

static int readable(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* name (e.g. "disc/SLUS_212.70") in the current folder, next to the program, or one folder up; NULL if none */
static const char *find_file(const char *name) {
    static char paths[2][1100];
    static int k;
    char *out = paths[k++ & 1], exe[1024];
    if (readable(name)) return name;
    if (platform_exe_dir(exe, sizeof exe)) return NULL;
    snprintf(out, 1100, "%s/%s", exe, name);
    if (readable(out)) return out;
    snprintf(out, 1100, "%s/../%s", exe, name);
    if (readable(out)) return out;
    return NULL;
}

/* the settings folder's iso.txt: the disc image chosen last time */
static void iso_memory(char *out, size_t n) {
    char dir[1024];
    platform_data_dir(dir, sizeof dir);
    snprintf(out, n, "%s/iso.txt", dir);
}

static char picked[1024];
static int picking;

static void SDLCALL on_pick(void *ud, const char *const *files, int filter) {
    (void)ud;
    (void)filter;
    if (files && files[0]) snprintf(picked, sizeof picked, "%s", files[0]);
    picking = 0;
}

/* asks for the disc image with a file picker; NULL if none was chosen */
static const char *ask_iso(void) {
    if (!SDL_Init(SDL_INIT_VIDEO)) return NULL;
    static const SDL_DialogFileFilter filters[] = {{"Disc image (MS Saga: A New Dawn, USA)", "iso"}, {"All files", "*"}};
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "MS Saga: A New Dawn",
                             "Choose your disc image of MS Saga: A New Dawn (USA, SLUS-21270).\n"
                             "It will be remembered for next time.", NULL);
    picking = 1;
    SDL_ShowOpenFileDialog(on_pick, NULL, NULL, filters, 2, NULL, false);
    while (picking) {
        SDL_Event e;
        SDL_WaitEventTimeout(&e, 50);
    }
    return picked[0] ? picked : NULL;
}

/* the disc image, as described at the top; remembers a picked one */
static const char *find_iso(const char *given) {
    static char kept[1024];
    if (given) return given;
    const char *env = getenv("MSSAGA_ISO");
    if (env && *env) return env;
    char mem[1100];
    iso_memory(mem, sizeof mem);
    FILE *f = fopen(mem, "r");
    if (f) {
        if (fgets(kept, sizeof kept, f)) {
            kept[strcspn(kept, "\r\n")] = 0;
            if (readable(kept)) { fclose(f); return kept; }
        }
        fclose(f);
    }
    const char *local = find_file("disc/game.iso");
    if (local) return local;
    const char *p = ask_iso();
    if (p && (f = fopen(mem, "w"))) {
        fprintf(f, "%s\n", p);
        fclose(f);
    }
    return p;
}

int main(int argc, char **argv) {
    platform_keep_args(argc, argv);           /* the settings menu's Restart game */
    /* SDL's SIGINT/SIGTERM handlers only queue a quit event, which --shot never reads: `timeout` and Ctrl+C
     * could not stop a test run. Keep the default signals (the window still closes with its close button). */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (argc >= 3 && !strcmp(argv[1], "--gs-replay")) {   /* a GS recording drawn again (port/gs/gsrec.c) */
        int gsrec_replay(const char *path, int warm);
        return gsrec_replay(argv[2], argc >= 4 ? atoi(argv[3]) : 30);
    }
    const char *elf = NULL, *iso = NULL, *gen_vu = NULL;
    int shots[64], nshots = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-q")) rt_verbose = 0;
        else if (!strcmp(argv[i], "-v")) rt_verbose = 2;
        else if (!strcmp(argv[i], "-vv")) rt_verbose = 3;
        else if (!strcmp(argv[i], "--trace")) rt_trace_on = 1;
        else if ((!strcmp(argv[i], "--iso") || !strcmp(argv[i], "--game")) && i + 1 < argc) iso = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) set_env("MSSAGA_DATA", argv[++i]);
        else if ((!strcmp(argv[i], "--widescreen") || !strcmp(argv[i], "--vsync") || !strcmp(argv[i], "--discord")) &&
                 i + 1 < argc) {
            int v = on_off(argv[i + 1]);
            if (v < 0) return fail("%s takes on or off, not %s", argv[i], argv[i + 1]);
            set_env(argv[i][2] == 'w' ? "MSSAGA_WIDESCREEN" : argv[i][2] == 'v' ? "MSSAGA_VSYNC" : "MSSAGA_DISCORD",
                    v ? "1" : "0");
            i++;
        }
        else if (!strcmp(argv[i], "--window") && i + 1 < argc) set_env("MSSAGA_WINDOW", argv[++i]);
        else if (!strcmp(argv[i], "--gen-vu") && i + 1 < argc) gen_vu = argv[++i];
        else if (!strcmp(argv[i], "--press") && i + 1 < argc) display_set_presses(argv[++i]);
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) {
            for (char *p = argv[++i]; *p && nshots < 64; p++) {     /* --shot 300,600: vertical blanks */
                shots[nshots++] = (int)strtol(p, &p, 10);
                if (!*p) break;
            }
        }
        else elf = argv[i];
    }
#ifdef _WIN32
    win_log_setup();                              /* after --data: the log goes there */
#endif
#ifdef MSSAGA_LINUX_RELEASE
    linux_log_setup();
#endif
    if (!elf) elf = find_file("disc/SLUS_212.70");
    if (gen_vu) {
        if (!elf) return fail("--gen-vu needs the game's executable (disc/SLUS_212.70)");                                 /* the build: only the executable is needed */
        memory_init();
        if (memory_load_elf(elf, &entry)) { fprintf(stderr, "cannot load %s\n", elf); return 1; }
        return vu_jit_generate(gen_vu);
    }
    if (!(iso = find_iso(iso)))
        return fail("No disc image was chosen. Start the program again, or give it with --iso <file>.");
    if (cdvd_open(iso)) {
        char mem[1100];
        iso_memory(mem, sizeof mem);
        remove(mem);                              /* ask again next time */
        return fail("Cannot read the disc image:\n%s\n\nStart the program again to choose another one.", iso);
    }
    static char from_iso[1100];
    if (!elf && extract_elf(from_iso, sizeof from_iso)) elf = from_iso;
    if (!elf)
        return fail("The game's executable (SLUS_212.70) is not on this disc image:\n%s\n\n"
                    "Is it MS Saga: A New Dawn (USA)?", iso);
    rt_functab = game_functab;
    rt_functab_count = game_functab_count;
    memory_init();
    if (memory_load_elf(elf, &entry)) return fail("Cannot load the game's executable:\n%s", elf);
    rt_log("main", "loaded %s, entry %08X, %d functions", elf, entry, rt_functab_count);
    perf_calibrate();
    prof_start();
    {
        extern int gpu_on;
        const char *r = getenv("MSSAGA_GS");
        gpu_on = !(r && !strcmp(r, "sw"));
    }
    pthread_t game;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 64 << 20);     /* deep guest call chains run on the host stack */
    pthread_create(&game, &a, game_main, NULL);
    platform_thread_name(game, "game");
    discord_start(nshots != 0);
    if (nshots) return display_shots(shots, nshots);
    return display_window();
}
