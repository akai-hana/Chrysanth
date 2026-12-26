/* ~>[^=-| chrysanth.c >-***<> */
/* X11 shader wallpaper renderer.
 *
 * Renders directly into the root window's GLX pixmap. Pauses for opaque
 * fullscreen/maximized windows, the screensaver, and DPMS blanking.
 *
 * Sections (file order): settings, state, process/X11 helpers, shaders,
 * surface/rendering, root wallpaper, window rules, compositor, events, GL,
 * options/config, shader selection/wrapper, command line/main.
 */

#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES 1
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <dirent.h>
#include <getopt.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xmd.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/dpms.h>
#include <X11/extensions/scrnsaver.h>

#include <GL/gl.h>
#include <GL/glx.h>

/* Diagnostics to stderr, prefixed "chrysanth: ". warn() logs a failure;
 * info() logs routine activity (-q silences it); die() logs and exits 1.
 * All are printf-checked via warn(). */
static bool quiet; /* -q */
static void __attribute__((format(printf, 1, 2))) warn(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("chrysanth: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
#define info(...) (quiet ? (void)0 : warn(__VA_ARGS__))
#define die(...) (warn(__VA_ARGS__), exit(1))

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof *(a)))
#define MAX_PROP_ITEMS 32     /* items read from a 32-bit window property (see getProp) */
#define COMM_LEN 15           /* longest process name in /proc/<pid>/stat (the kernel's comm) */
#define EXE_PATH_MAX 4096     /* buffer for this binary's path */
#define MAX_XERRORS_SHOWN 8   /* X protocol errors printed (all are counted) */
#define DPMS_POLL_SEC 1.0     /* how often DPMS is polled: Xlib has no event for it */
#define COMP_EXIT_TRIES 50    /* after SIGTERM, wait this many polls for the compositor to exit... */
#define COMP_EXIT_POLL_MS 20  /* ...spaced this many milliseconds apart */
#define STALL_MIN_SEC 0.25    /* after a stall, cap a frame's dt at max(this, STALL_PERIODS frame periods) */
#define STALL_PERIODS 4.0
#define OPACITY_OPAQUE 0xffffffffUL /* _NET_WM_WINDOW_OPACITY of a fully opaque window */
#define COVER_TOL 2                /* pixels of WM border/gap tolerated for a fullscreen cover */
#define FPS_MIN 0.01               /* accepted frame rates (-F): keeps 1/fps sane... */
#define FPS_MAX 1000.0
#define SPEED_MAX 1e6              /* ...and keeps shader time and its float uniform from overflowing */
#define MAXIMIZED_GAP 64           /* pixels of WM chrome/panel tolerated around a maximized window */
#define MAXIMIZED_COVER 95         /* percentage of the root's area a maximized window must cover */
#define DYN_SCALE_MIN 0.1          /* automatic scaling (-D) never renders below this fraction of the root */
#define DYN_SCALE_DOWN 0.85        /* ...drops by this factor when frames are consistently late... */
#define DYN_SCALE_UP 1.1           /* ...and rises by this factor when there is headroom */
#define DYN_SLOW_FRAMES 5          /* late frames in a row before the scale drops */
#define DYN_FAST_FRAMES 120        /* fast frames in a row before it rises */
#define DYN_COOLDOWN 1.0           /* seconds between automatic scale changes */
#define DYN_BUSY 0.85              /* a frame this close to the target period counts as late */
#define DYN_IDLE 0.50              /* a frame this far below it counts as idle */

/* A growable list of borrowed string pointers. */
typedef struct { const char **v; int n; } StrList;
static void listAdd(StrList *l, const char *item) {
    if (!(l->v = realloc(l->v, (l->n + 1) * sizeof *l->v))) die("out of memory");
    l->v[l->n++] = item;
}

static char *dupStr(const char *s) { char *d = strdup(s); if (!d) die("out of memory"); return d; }
static char *dupStrn(const char *s, size_t n) { char *d = strndup(s, n); if (!d) die("out of memory"); return d; }

/* Settings (filled from the config file and command line) */
static char *shaderPath; /* -f: shader file or directory of .frag files */
static char *compositor; /* -C: compositor command */
static char *wrapCmd;    /* -W: wrapper command to re-exec ourselves under */
static double speed = 1.0, scale = 1.0, scaleMax = 1.0, fps = 30.0; /* double: avoid float overflow before range check */
static double wrapSec;     /* -T: wrap shader time to 0 after this many seconds; 0: never */
static bool dynamicScale;  /* -D: lower the render scale automatically when the shader cannot keep up */
static StrList pauseExempt;       /* -k: WM_CLASS names whose fullscreen windows don't pause the shader */
static StrList killComp;          /* -K: WM_CLASS/title names whose fullscreen windows stop the compositor */
static StrList killCompBorderless; /* -B: WM_CLASS names detected as fullscreen from geometry alone */
static char *compProc;     /* -N: compositor process name when it cannot be guessed from -C */
static char compName[64] = "picom"; /* process for -K / running check: -N or derived from -C; empty: unknown, both off */

/* Runtime state */
static bool quitFlag, reloadFlag; /* set in the main loop (signalfd, file watch): no signal handlers */
static int sfd = -1;              /* signalfd for SIGINT/SIGTERM/SIGHUP/SIGUSR1, which are blocked */
static sigset_t origMask;         /* signal mask we started with: children get it back */
static int xerrors;               /* X protocol errors seen so far (counted, never fatal) */
static bool xerrQuiet;            /* expected right now (context probing): counted, not printed */

static Display *d;
static Window root, watched; /* watched: active window whose state changes wake us up */
static XWindowAttributes wa;
/* Atoms in A[] are filled from atomNames[]; _XROOTPMAP_ID and ESETROOT_PMAP_ID are what picom reads. */
enum { A_ACTIVE, A_STATE, A_FULLSCREEN, A_MAXVERT, A_MAXHORZ, A_OPACITY, A_ROOTPMAP, A_ESETPMAP, A_NETNAME, A_UTF8, A_COUNT };
static char *atomNames[A_COUNT] = {
    [A_ACTIVE] = "_NET_ACTIVE_WINDOW", [A_STATE] = "_NET_WM_STATE", [A_FULLSCREEN] = "_NET_WM_STATE_FULLSCREEN",
    [A_MAXVERT] = "_NET_WM_STATE_MAXIMIZED_VERT", [A_MAXHORZ] = "_NET_WM_STATE_MAXIMIZED_HORZ", [A_OPACITY] = "_NET_WM_WINDOW_OPACITY",
    [A_ROOTPMAP] = "_XROOTPMAP_ID", [A_ESETPMAP] = "ESETROOT_PMAP_ID", [A_NETNAME] = "_NET_WM_NAME", [A_UTF8] = "UTF8_STRING",
};
static Atom A[A_COUNT];

static bool hasXfixes; /* XFIXES selection events keep `composited` current without polling */
static int xfEvBase;   /* first event number of the XFIXES extension */
static Atom aCM;       /* _NET_WM_CM_Sn: selection owned by the running EWMH compositor */
static bool composited; /* ...and whether it currently has an owner */

static int rrEvBase;  /* first event number of the XRandR extension */
static bool hasRandr, dirtyFs = true, dirtyScreen, fsPaused, fsKill; /* fsKill: a -K window is fullscreen, so the compositor must not be started */
static bool hasDpms, blanked; /* DPMS is usable / monitor is blanked (standby, suspend, off) */
static int ssEvBase;  /* first event number of the MIT-SCREEN-SAVER extension */
static bool hasSaver, saverOn; /* usable / idle timeout (xset s) active, which xss-lock follows */
static double nextDpmsT, nextCompCheck, nextT; /* monoSec() times: next DPMS poll / compositor check / next frame due */

static GLXContext ctx;
static GLXFBConfig fbcfg; /* config of `ctx` and of the GLX pixmap */
static bool fbDbl;        /* double-buffered: draw to the front buffer */
static unsigned prog;     /* current shader program */
enum { DYN_NONE, DYN_DATE, DYN_ANIM }; /* what can change the output: nothing, only iDate (1 Hz), or time/frame (at fps) */
static int dynKind = DYN_ANIM;
static bool needRender = true; /* current surface/program has not been drawn yet */
static double dynScaleNext;    /* monoSec() time of the next automatic scale change */
static int dynSlow, dynFast;   /* consecutive late / early frames */
static const char *fragFile;   /* shader file actually loaded: the candidate that compiled (see resolveShader), reloaded and watched */
static StrList cands;          /* shader files to try, in order */
static int ino = -1;           /* inotify fd watching the shader's directory (-1: no reload on save) */
static const char *watchName;  /* shader's file name without its directory */

/* Compositor lifecycle: IDLE is normal; ABSENT/STOPPED remember a fullscreen -K window that stopped or found no compositor. */
enum { COMP_IDLE, COMP_ABSENT, COMP_STOPPING, COMP_STOPPING_RESTART, COMP_STOPPED, COMP_RESTART, COMP_RESTART_FROM_ABSENT };
static int compState = COMP_IDLE;
static double compStopUntil, nextCompPoll; /* when to stop waiting for exit / when to check /proc again */

/* Everything whose size depends on the screen resolution. */
static struct Surface {
    int w, h, rw, rh; /* root size, render size (root * scale) */
    bool announced;   /* the root properties already point at pm (see publish) */
    Pixmap pm;
    GLXPixmap gp;     /* the GLX pixmap wrapping pm */
    unsigned fbo, rb; /* offscreen target when rendering below full size; 0: the shader renders straight into the pixmap */
} S;

/* Process and X11 helpers */
static double monoSec(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* Run a shell command in the background; it is never waited for (SIGCHLD is ignored). */
static void spawn(const char *cmd) {
    pid_t pid = fork();
    if (pid < 0) { warn("cannot start %s: %s", cmd, strerror(errno)); return; }
    if (pid) return;
    sigprocmask(SIG_SETMASK, &origMask, NULL); /* blocked mask and ignored SIGCHLD both survive exec */
    signal(SIGCHLD, SIG_DFL);
    if (setsid() < 0) warn("setsid: %s", strerror(errno)); /* best effort: own session/process group isolates from terminal signals */
    /* -W may set DRI_PRIME; a child choosing its own GPU must not inherit it: picom on the iGPU lacks
       EGL_KHR_image_pixmap (EGL) / GLX_EXT_texture_from_pixmap (GLX) and exits. A compositor that needs a GPU sets it itself. */
    unsetenv("DRI_PRIME");
    /* Detach stdin/stdout; keep stderr for startup errors. */
    if (!freopen("/dev/null", "r", stdin)) { /* best effort */ }
    if (!freopen("/dev/null", "w", stdout)) { /* best effort */ }
    if (d) close(ConnectionNumber(d)); /* not CLOEXEC on every libX11: the compositor must not keep our X client alive */
    execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
    warn("cannot run %s: %s", cmd, strerror(errno));
    _exit(127);
}

/* X errors are never fatal: count all so setup can compare before/after, print the first MAX_XERRORS_SHOWN.
   BadWindow is routine for vanished windows: neither counted nor printed. */
static int onXError(Display *dpy, XErrorEvent *e) {
    static int shown;
    char text[128];
    if (e->error_code == BadWindow) return 0;
    xerrors++;
    if (xerrQuiet || shown >= MAX_XERRORS_SHOWN) return 0;
    shown++;
    XGetErrorText(dpy, e->error_code, text, sizeof text);
    warn("X error: %s (request %d.%d, resource 0x%lx)", text, e->request_code, e->minor_code, e->resourceid);
    return 0;
}

/* A lost X connection is fatal; without this Xlib exits silently by default. */
static int onXIOError(Display *dpy) { (void)dpy; warn("X server connection lost"); _exit(1); }

static void drainSignals(void) {
    struct signalfd_siginfo si;
    for (;;) {
        ssize_t n = read(sfd, &si, sizeof si);
        if (n == (ssize_t)sizeof si) {
            if (si.ssi_signo == SIGUSR1) reloadFlag = true;
            else quitFlag = true; /* SIGINT, SIGTERM, SIGHUP */
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && errno == EAGAIN) {
            break;
        } else {
            warn("signalfd read failed: %s", n < 0 ? strerror(errno) : "unexpected EOF");
            quitFlag = true;
            break;
        }
    }
}

/* Block handled signals and read them via signalfd: no handlers, and a signal arriving before poll
   still leaves the fd readable, so it cannot be missed. */
static void setupSignals(void) {
    static const int sigs[] = {SIGINT, SIGTERM, SIGHUP, SIGUSR1};
    sigset_t blocked; sigemptyset(&blocked);
    for (int i = 0; i < ARRAY_LEN(sigs); i++) sigaddset(&blocked, sigs[i]);
    sigprocmask(SIG_BLOCK, &blocked, &origMask);
    if ((sfd = signalfd(-1, &blocked, SFD_NONBLOCK | SFD_CLOEXEC)) < 0) die("cannot create signalfd");
    signal(SIGCHLD, SIG_IGN); /* spawned children are never waited for; don't leave zombies */
}

static void openDisplay(void) {
    if (!(d = XOpenDisplay(NULL))) die("cannot open display");
    XSetErrorHandler(onXError);
    XSetIOErrorHandler(onXIOError);
    root = DefaultRootWindow(d);
    XInternAtoms(d, atomNames, A_COUNT, False, A);
    char cm[32];
    snprintf(cm, sizeof cm, "_NET_WM_CM_S%d", DefaultScreen(d)); /* the compositor selection: one per screen */
    aCM = XInternAtom(d, cm, False);
}

/* Copy up to MAX_PROP_ITEMS 32-bit items of type `type` into out[]. Returns count, or 0 if absent/wrong type. */
static int getProp(Window w, Atom a, Atom type, unsigned long out[MAX_PROP_ITEMS]) {
    Atom t; int fmt; unsigned long n = 0, left; unsigned char *p = NULL;
    if (XGetWindowProperty(d, w, a, 0, MAX_PROP_ITEMS, False, type, &t, &fmt, &n, &left, &p) != Success) return 0;
    if (fmt == 32 && t == type && n) memcpy(out, p, n * sizeof *out); else n = 0;
    if (p) XFree(p);
    return (int)n;
}

/* Shaders */
/* Read a regular file into a NUL-terminated buffer, or return NULL after warning. */
static char *readFile(const char *path) {
    FILE *f = fopen(path, "rb"); struct stat st; char *s = NULL;
    if (!f) { warn("%s: %s", path, strerror(errno)); return NULL; }
    if (fstat(fileno(f), &st) || !S_ISREG(st.st_mode) || !(s = calloc(st.st_size + 1, 1)) || fread(s, 1, st.st_size, f) != (size_t)st.st_size) {
        warn("read failed: %s", path);
        free(s); s = NULL;
    }
    fclose(f);
    return s;
}

/* Fullscreen triangle from gl_VertexID, no VBO: (-1,-1), (3,-1), (-1,3). Clipped, so no overlap along a quad's seam. */
static const char *fullscreenVert =
    "#version 330 core\n"
    "void main() {\n"
    "    gl_Position = vec4(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0, 0.0, 1.0);\n"
    "}\n";

/* Known uniforms. `name`: Shadertoy name (auto-declared if missing in Shadertoy shaders);
   `alias`: plain-shader alternative, looked up first. */
enum { U_TIME, U_RES, U_DELTA, U_FRAME, U_DATE, U_MOUSE, U_FRAMERATE, U_SAMPLERATE, U_COUNT };
static const struct { const char *name, *alias, *type; } uniDefs[U_COUNT] = {
    [U_TIME]  = {"iTime",       "time",       "float"},
    [U_RES]   = {"iResolution", "resolution", "vec3"},
    [U_DELTA] = {"iTimeDelta",  NULL,         "float"},
    [U_FRAME] = {"iFrame",      NULL,         "int"},
    [U_DATE]  = {"iDate",       NULL,         "vec4"},
    [U_MOUSE] = {"iMouse",      NULL,         "vec4"},
    [U_FRAMERATE]  = {"iFrameRate",  NULL,    "float"},
    [U_SAMPLERATE] = {"iSampleRate", NULL,    "float"},
};
static struct { GLint loc; GLenum type; } U[U_COUNT]; /* location (-1: unused) and GLSL type in the current program */

static bool isIdent(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* First whole-identifier occurrence of `word` at/after `p` (text starts at `src`), or NULL. */
static const char *findWord(const char *src, const char *p, const char *word) {
    for (p = strstr(p, word); p; p = strstr(p + 1, word))
        if (!(p > src && isIdent(p[-1])) && !isIdent(p[strlen(word)])) return p;
    return NULL;
}

/* Blank comments in `s` in place (chars -> spaces, newlines kept) so keyword scans skip commented-out
   code while preserving offsets and line numbers. */
static void blankComments(char *s) {
    for (char *p = s; *p;) {
        if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') *p++ = ' ';
        } else if (p[0] == '/' && p[1] == '*') {
            p[0] = p[1] = ' ';
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                if (*p != '\n') *p = ' ';
                p++;
            }
            if (*p) { p[0] = p[1] = ' '; p += 2; }
        } else {
            p++;
        }
    }
}

/* Does comment-blanked `src` declare `name` as a uniform? The statement containing `name` (back to
   previous ; { } or start) must contain `uniform`; handles multi-line and same-line declarations.
   Whole-identifier match only (`iTimeDelta` does not declare `iTime`). */
static bool declares(const char *src, const char *name) {
    for (const char *p = findWord(src, src, name); p; p = findWord(src, p + 1, name)) {
        const char *st = p, *u;
        while (st > src && !strchr(";{}", st[-1])) st--;
        u = findWord(st, st, "uniform");
        if (u && u < p) return true;
    }
    return false;
}

/* Does the #version line select GLES (common in Shadertoy WebGL exports), which desktop GL cannot compile? */
static bool esVersion(const char *v) {
    /* #version <number> [profile]: only "es" is GLES; GLES 1.00 (100) predates profiles. Token parse ignores trailing comments. */
    const char *p = v;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "#version", 8)) return false;
    p += 8;
    while (*p == ' ' || *p == '\t') p++;
    char *end;
    long num = strtol(p, &end, 10);
    if (end == p) return false;
    if (num == 100) return true;
    p = end;
    while (*p == ' ' || *p == '\t') p++;
    return !strncmp(p, "es", 2) && (p[2] == '\0' || p[2] == ' ' || p[2] == '\t' || p[2] == '\r' || p[2] == '/');
}

/* Move #extension directives above injected uniforms (they must precede declarations),
   blanking their original lines in `body` to preserve line numbers. */
static void hoistExtensions(FILE *m, const char *scan, char *body) {
    for (const char *line = scan; *line;) {
        const char *nl = strchr(line, '\n'), *p = line + strspn(line, " \t");
        size_t n = nl ? (size_t)(nl - line) : strlen(line);
        if (!strncmp(p, "#extension", 10) && (p[10] == ' ' || p[10] == '\t' || p[10] == '\0' || p[10] == '\r')) {
            fwrite(line, 1, n, m);
            fputc('\n', m);
            memset(body + (line - scan), ' ', n);
        }
        line = nl ? nl + 1 : line + n;
    }
}

/* Pass plain shaders through unchanged; wrap Shadertoy shaders (mainImage, no main) with uniforms and main().
   *channels reports iChannel use. Detection scans a comment-blanked copy. */
static char *prepareFrag(const char *src, bool *toy, bool *channels) {
    char *scan = dupStr(src);
    blankComments(scan);
    *channels = strstr(scan, "iChannel") != NULL; /* iChannel0..3, iChannelTime, iChannelResolution: unsupported texture/buffer/audio inputs */
    *toy = findWord(scan, scan, "mainImage") && !findWord(scan, scan, "main"); /* whole words: mainImage is not main */
    if (!*toy) { free(scan); return dupStr(src); }

    static const char *tail =
        "\nout vec4 wsFragColor;\n"
        "void main() {\n"
        "    vec4 c = vec4(0.0, 0.0, 0.0, 1.0);\n"
        "    mainImage(c, gl_FragCoord.xy);\n"
        "    wsFragColor = vec4(c.rgb, 1.0);\n"
        "}\n";

    char *body = dupStr(src), version[128] = "#version 330 core";
    char *v = strstr(scan, "#version"); /* comments are blanked, so this is never a commented line */
    if (v) { /* keep the author's version line; blank it in the body so line numbers still match */
        char *bp = body + (v - scan), *e = strchr(bp, '\n');
        size_t n = e ? (size_t)(e - bp) : strlen(bp);
        snprintf(version, sizeof version, "%.*s", (int)MIN(n, sizeof version - 1), bp);
        memset(bp, ' ', n);
    }
    /* Desktop GL 3.3 core cannot compile a GLES #version; precision qualifiers are valid (ignored) in desktop GLSL. */
    if (esVersion(version)) snprintf(version, sizeof version, "#version 330 core");

    char *out = NULL; size_t outLen = 0;
    FILE *m = open_memstream(&out, &outLen);
    if (!m) die("out of memory");
    fprintf(m, "%s\n", version);
    hoistExtensions(m, scan, body);
    for (int i = 0; i < U_COUNT; i++)
        if (!declares(scan, uniDefs[i].name)) fprintf(m, "uniform %s %s;\n", uniDefs[i].type, uniDefs[i].name);
    fprintf(m, "#line 1\n%s%s", body, tail);
    fclose(m); /* `out` is valid from here on */
    free(body);
    free(scan);
    return out;
}

/* true if shader (or, with isProg, program) `obj` compiled (linked); otherwise prints its log */
static bool buildOk(unsigned obj, bool isProg, const char *what) {
    int ok = 0; char msg[4096] = "";
    (isProg ? glGetProgramiv : glGetShaderiv)(obj, isProg ? GL_LINK_STATUS : GL_COMPILE_STATUS, &ok);
    if (!ok) {
        (isProg ? glGetProgramInfoLog : glGetShaderInfoLog)(obj, sizeof msg, NULL, msg);
        warn("%s failed to %s:\n%s", what, isProg ? "link" : "compile", msg);
    }
    return ok;
}

/* Return 0 after warning (not exit) so a failed reload keeps the old shader. */
static unsigned compile(const char *src, GLenum type, const char *what) {
    unsigned sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    if (buildOk(sh, false, what)) return sh;
    glDeleteShader(sh);
    return 0;
}

static unsigned buildProgram(const char *path) {
    char *raw = readFile(path);
    if (!raw) return 0;
    bool toy, channels;
    char *src = prepareFrag(raw, &toy, &channels);
    free(raw);
    info("%s: %s shader", path, toy ? "Shadertoy" : "plain");
    if (channels) warn("%s uses iChannel inputs (textures, buffers, audio), which are not supported: expect a build error, or black where they are sampled", path);

    unsigned vs = compile(fullscreenVert, GL_VERTEX_SHADER, "vertex shader"), fs = compile(src, GL_FRAGMENT_SHADER, path), p = 0;
    free(src);
    if (vs && fs) {
        p = glCreateProgram();
        glAttachShader(p, vs);
        glAttachShader(p, fs);
        glLinkProgram(p);
        if (!buildOk(p, true, path)) { glDeleteProgram(p); p = 0; }
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    return p;
}

static void setResolution(void) {
    if (U[U_RES].loc < 0) return;
    if (U[U_RES].type == GL_FLOAT_VEC3) glUniform3f(U[U_RES].loc, S.rw, S.rh, 1.0f);
    else if (U[U_RES].type == GL_INT_VEC2) glUniform2i(U[U_RES].loc, S.rw, S.rh);
    else glUniform2f(U[U_RES].loc, S.rw, S.rh);
}

/* look up the (current) program's uniforms in one pass over its active ones, and set the constant ones */
static void bindUniforms(void) {
    bool viaAlias[U_COUNT] = {false};
    GLint count = 0;
    for (int k = 0; k < U_COUNT; k++) U[k].loc = -1;
    glGetProgramiv(prog, GL_ACTIVE_UNIFORMS, &count);
    for (GLint i = 0; i < count; i++) {
        char nm[128]; GLint len, size; GLenum ty;
        glGetActiveUniform(prog, i, sizeof nm, &len, &size, &ty, nm);
        for (int k = 0; k < U_COUNT; k++) {
            bool isAlias = uniDefs[k].alias && !strcmp(nm, uniDefs[k].alias);
            if (!isAlias && (strcmp(nm, uniDefs[k].name) || viaAlias[k])) continue; /* the alias wins over the Shadertoy name */
            U[k].loc = glGetUniformLocation(prog, nm);
            U[k].type = ty;
            viaAlias[k] |= isAlias;
        }
    }
    setResolution();
    if (U[U_FRAMERATE].loc >= 0) glUniform1f(U[U_FRAMERATE].loc, (float)fps);
    if (U[U_SAMPLERATE].loc >= 0) glUniform1f(U[U_SAMPLERATE].loc, 44100.0f); /* Shadertoy's default audio sample rate */
    if (U[U_MOUSE].loc >= 0) glUniform4f(U[U_MOUSE].loc, 0, 0, 0, 0);
    /* Which inputs can change output: iDate only -> 1 Hz; nothing live -> redraw only on surface/program change. */
    bool timeLive = U[U_TIME].loc >= 0 || U[U_DELTA].loc >= 0;
    if (U[U_FRAME].loc >= 0 || (speed != 0 && timeLive)) dynKind = DYN_ANIM;
    else if (U[U_DATE].loc >= 0) dynKind = DYN_DATE;
    else dynKind = DYN_NONE;
}

static void setDateUniform(void) { /* cached: iDate only changes once per second */
    static time_t last = (time_t)-1;
    static struct tm lt;
    time_t tt = time(NULL);
    if (tt != last) {
        last = tt;
        if (!localtime_r(&tt, &lt)) memset(&lt, 0, sizeof lt);
    }
    glUniform4f(U[U_DATE].loc, lt.tm_year + 1900, lt.tm_mon, lt.tm_mday, lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec);
}

static void setUniforms(double t, double dt, unsigned long frame) {
    if (U[U_TIME].loc >= 0) glUniform1f(U[U_TIME].loc, (float)t);
    if (U[U_DELTA].loc >= 0) glUniform1f(U[U_DELTA].loc, (float)(dt * speed));
    if (U[U_FRAME].loc >= 0) {
        if (U[U_FRAME].type == GL_INT) glUniform1i(U[U_FRAME].loc, (int)(frame & 0x7fffffff));
        else glUniform1f(U[U_FRAME].loc, (float)(frame & 0xffffff)); /* a float counts exactly up to 2^24 */
    }
    if (U[U_DATE].loc >= 0) setDateUniform();
}

static void surfaceScale(double ns);

/* Make np current and delete the old program (glDeleteProgram ignores 0). */
static void useProgram(unsigned np) {
    glDeleteProgram(prog);
    prog = np;
    glUseProgram(prog);
    bindUniforms();
    needRender = true;
    if (dynKind != DYN_ANIM && scale != scaleMax) surfaceScale(scaleMax); /* static shaders should be drawn at full quality */
}

static void reloadShader(void) {
    unsigned np = buildProgram(fragFile);
    if (!np) { warn("reload failed, keeping the previous shader"); return; }
    useProgram(np);
    info("shader reloaded");
}

/* Watch the shader's directory, not the file: editors replace files on save. */
static void setupWatch(const char *path) {
    char *dir = dupStr(path);
    char *slash = strrchr(dir, '/');
    watchName = dupStr(slash ? slash + 1 : dir);
    if (slash) *slash = 0;
    ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ino < 0 || inotify_add_watch(ino, !slash ? "." : *dir ? dir : "/", IN_CLOSE_WRITE | IN_MOVED_TO) < 0) {
        warn("inotify (reload on save disabled, SIGUSR1 still works): %s", strerror(errno));
        if (ino >= 0) close(ino);
        ino = -1;
    }
    free(dir);
}

static void drainWatch(void) {
    char buf[4096] __attribute__((aligned(8)));
    while (ino >= 0) {
        ssize_t n = read(ino, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n < 0) {
            warn("inotify read failed (reload on save disabled, SIGUSR1 still works): %s", strerror(errno));
            close(ino);
            ino = -1;
            break;
        }
        if (n == 0) break;
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *e = (struct inotify_event *)p;
            if (e->mask & IN_Q_OVERFLOW) reloadFlag = true;
            else if (e->len && !strcmp(e->name, watchName)) reloadFlag = true;
            p += sizeof *e + e->len;
        }
    }
}

/* Surface and rendering */
/* Below full size, render to an RGBA8 offscreen target then upscale: RGBA8 is guaranteed renderable, RGB8 is not. */
static void fboDestroy(void);

static void fboCreate(void) {
    glGenRenderbuffers(1, &S.rb);
    glGenFramebuffers(1, &S.fbo);
    if (!S.rb || !S.fbo) { fboDestroy(); die("cannot create offscreen target"); }
    glBindRenderbuffer(GL_RENDERBUFFER, S.rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, S.rw, S.rh);
    glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, S.rb);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) die("framebuffer incomplete (status 0x%x)", status);
}

static void fboDestroy(void) {
    if (S.fbo) { glDeleteFramebuffers(1, &S.fbo); S.fbo = 0; }
    if (S.rb) { glDeleteRenderbuffers(1, &S.rb); S.rb = 0; }
}

/* Recreate offscreen target when below full size; otherwise render straight to the pixmap. */
static void fboRefresh(void) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    fboDestroy();
    if (S.rw != S.w || S.rh != S.h) fboCreate();
}

/* Select default framebuffer; configure draw buffer (front if double-buffered) and viewport. */
static void bindOutput(void) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (fbDbl) glDrawBuffer(GL_FRONT); /* the default framebuffer's draw buffer sticks across binds */
    glViewport(0, 0, S.rw, S.rh);       /* viewport is context state, not framebuffer state */
}

static int scaledSize(int px, double sc) { return (int)fmax(px * sc + 0.5, 1); } /* at least 1 pixel */

/* The root-sized pixmap, wrapped as a GLX pixmap that GL renders into (made current here). */
static void surfaceCreate(int w, int h) {
    S = (struct Surface){.w = w, .h = h};
    S.rw = scaledSize(w, scale);
    S.rh = scaledSize(h, scale);
    S.pm = XCreatePixmap(d, root, w, h, wa.depth);
    if (S.pm == None) die("cannot create root pixmap");
    int before = xerrors;
    S.gp = glXCreatePixmap(d, fbcfg, S.pm, NULL);
    XSync(d, False);
    if (!S.gp || xerrors != before || !glXMakeCurrent(d, S.gp, ctx)) die("cannot render into the GLX pixmap");
    fboRefresh();
    bindOutput();
    needRender = true;
    info("%dx%d, rendering at %dx%d%s", w, h, S.rw, S.rh, S.fbo ? "" : " (no intermediate buffer)");
}

static void surfaceDestroy(void) {
    glFinish();
    fboDestroy();
    glXMakeCurrent(d, None, NULL); /* surfaceCreate binds the next GLX pixmap */
    glXDestroyPixmap(d, S.gp);
    XFreePixmap(d, S.pm);
    memset(&S, 0, sizeof S);
}

/* Change the render scale without recreating the root-sized pixmap: only the offscreen target changes. */
static void surfaceScale(double ns) {
    if (ns < DYN_SCALE_MIN) ns = DYN_SCALE_MIN;
    if (ns > scaleMax) ns = scaleMax;
    int rw = scaledSize(S.w, ns), rh = scaledSize(S.h, ns);
    if (rw == S.rw && rh == S.rh) { scale = ns; return; }
    scale = ns; S.rw = rw; S.rh = rh;
    fboRefresh();
    bindOutput();
    setResolution();
    needRender = true;
    info("render scale %.2f: %dx%d", scale, S.rw, S.rh);
}

/* -D: drop the render scale when frames run late, raise it again when there is headroom (only animated shaders) */
static void adaptScale(double renderSec, double period, double now) {
    if (!dynamicScale || dynKind != DYN_ANIM || now < dynScaleNext) return;
    if (renderSec > DYN_BUSY * period) {
        dynFast = 0;
        if (++dynSlow >= DYN_SLOW_FRAMES) {
            dynSlow = 0; dynScaleNext = now + DYN_COOLDOWN;
            if (scale > DYN_SCALE_MIN + 1e-9) surfaceScale(scale * DYN_SCALE_DOWN);
        }
    } else if (renderSec < DYN_IDLE * period) {
        dynSlow = 0;
        if (++dynFast >= DYN_FAST_FRAMES) {
            dynFast = 0; dynScaleNext = now + DYN_COOLDOWN;
            if (scale < scaleMax - 1e-9) surfaceScale(scale * DYN_SCALE_UP);
        }
    } else {
        dynSlow = dynFast = 0;
    }
}

/* `run` is the running shader time, `dt` the real seconds since the previous frame */
static void renderFrame(double run, double dt, unsigned long frame) {
    glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    setUniforms(run, dt, frame);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (S.fbo) { /* GLX pixmap has window orientation (row 0 bottom): no flip */
        glBindFramebuffer(GL_READ_FRAMEBUFFER, S.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, S.rw, S.rh, 0, 0, S.w, S.h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    glXWaitGL(); /* make GL drawing visible to X (waits for GL, no glFinish) */
}

/* Root wallpaper */
/* Set a root pixmap property (_XROOTPMAP_ID or ESETROOT_PMAP_ID) to `pm`. */
static void setPmapProp(Atom prop, Pixmap pm) {
    XChangeProperty(d, root, prop, XA_PIXMAP, 32, PropModeReplace, (unsigned char *)&pm, 1);
}

/* An EWMH compositor hides root contents; rewriting _XROOTPMAP_ID makes it repaint (cheaper than per-frame XClearWindow).
   XFIXES tracks ownership; without it, poll once a second. */
static void setComposited(bool on) {
    if (on == composited) return;
    composited = on;
    info("compositor %s: %s the root every frame", on ? "detected" : "gone", on ? "not clearing" : "clearing");
    /* New compositor needs one PropertyNotify to pick up an existing (e.g. static) frame; without one, clear root once. */
    if (S.announced) {
        if (on) setPmapProp(A[A_ROOTPMAP], S.pm);
        else XClearWindow(d, root);
        XFlush(d);
    }
}

static void updateComposited(double now) {
    if (hasXfixes || now < nextCompCheck) return;
    nextCompCheck = now + 1.0;
    setComposited(aCM && XGetSelectionOwner(d, aCM) != None);
}

/* Put current frame on screen. With a compositor, rewrite _XROOTPMAP_ID each frame (GL raises no damage;
   PropertyNotify triggers repaint). Without one, property write + XClearWindow suffice. Set ESETROOT_PMAP_ID
   once per surface to match. */
static void publish(void) {
    if (!S.announced) {
        XSetWindowBackgroundPixmap(d, root, S.pm);
        setPmapProp(A[A_ESETPMAP], S.pm);
        setPmapProp(A[A_ROOTPMAP], S.pm);
        S.announced = true;
    } else if (composited) {
        setPmapProp(A[A_ROOTPMAP], S.pm); /* only a compositor needs the per-frame PropertyNotify */
    }
    if (!composited) XClearWindow(d, root); /* without a compositor, this is what puts the new frame on screen */
    XFlush(d);
}

/* On clean exit, copy last frame into a RetainPermanent pixmap and point root properties at it; the live
   pixmap dies with our connection. Next wallpaper setter or our takeOverRoot() frees it via XKillClient. */
static void leaveStill(void) {
    if (!S.pm || !S.announced) return; /* nothing drawn yet (early quit/resize): new pixmap contents would be undefined */
    glFinish(); glXWaitGL();
    Pixmap still = XCreatePixmap(d, root, S.w, S.h, wa.depth);
    if (still == None) { warn("cannot create still pixmap"); return; }
    GC gc = XCreateGC(d, still, 0, NULL);
    if (!gc) { warn("cannot create still pixmap GC"); XFreePixmap(d, still); return; }
    XCopyArea(d, S.pm, still, gc, 0, 0, S.w, S.h, 0, 0);
    XFreeGC(d, gc);
    XSetWindowBackgroundPixmap(d, root, still);
    setPmapProp(A[A_ROOTPMAP], still);
    setPmapProp(A[A_ESETPMAP], still);
    XClearWindow(d, root);
    XSetCloseDownMode(d, RetainPermanent);
    XSync(d, False);
}

/* Kill owner of current root pixmap (stale previous run or setter), then clear stale properties.
   Only when _XROOTPMAP_ID == ESETROOT_PMAP_ID (Esetroot convention): a lone _XROOTPMAP_ID may mean something else.
   Must run before creating any X resource: reused IDs could collide with the stale pixmap, and XKillClient would kill us. */
static void takeOverRoot(void) {
    unsigned long v[MAX_PROP_ITEMS], e[MAX_PROP_ITEMS];
    if (getProp(root, A[A_ROOTPMAP], XA_PIXMAP, v) == 1 && getProp(root, A[A_ESETPMAP], XA_PIXMAP, e) == 1 && v[0] && v[0] == e[0]) {
        xerrQuiet = true; /* a stale id (owner already gone) answers BadValue: expected, not worth printing */
        XKillClient(d, v[0]);
        XSync(d, False);
        xerrQuiet = false;
    }
    XDeleteProperty(d, root, A[A_ROOTPMAP]);
    XDeleteProperty(d, root, A[A_ESETPMAP]);
    XSync(d, False);
}

/* Window rules */
/* Is `s` in `l`? Items with * or ? are fnmatch globs (`\` quotes); others match exactly. */
static bool inList(const StrList *l, const char *s) {
    for (int k = 0; s && k < l->n; k++) {
        const char *item = l->v[k];
        if (strpbrk(item, "*?") ? !fnmatch(item, s, 0) : !strcmp(item, s)) return true;
    }
    return false;
}

/* Does the window's WM_CLASS (instance or class) or, with `withTitle`, its title (_NET_WM_NAME, else legacy WM_NAME) match `l`? */
static bool matches(Window win, const StrList *l, bool withTitle) {
    if (!l->n) return false;
    bool hit = false;
    XClassHint h = {0};
    if (XGetClassHint(d, win, &h)) { hit = inList(l, h.res_name) || inList(l, h.res_class); XFree(h.res_name); XFree(h.res_class); }
    if (hit || !withTitle) return hit;
    Atom t; int fmt; unsigned long n = 0, left; unsigned char *p = NULL; /* the UTF-8 title, _NET_WM_NAME */
    if (XGetWindowProperty(d, win, A[A_NETNAME], 0, 1024, False, A[A_UTF8], &t, &fmt, &n, &left, &p) == Success && t == A[A_UTF8] && p && fmt == 8 && n && strlen((char *)p) == n)
        hit = inList(l, (char *)p); /* Xlib NUL-terminates the property; an embedded NUL must not truncate the match */
    if (p) XFree(p);
    char *legacy = NULL; /* the old WM_NAME */
    if (!hit && XFetchName(d, win, &legacy) && legacy) { hit = inList(l, legacy); XFree(legacy); }
    return hit;
}

enum { FS_NO, FS_PAUSE, FS_KILL }; /* nothing, pause the shader, or pause and stop the compositor */

/* Whether `win` covers root; allowChrome tolerates WM borders/gaps/panel but requires MAXIMIZED_COVER area. */
static bool coversRoot(Window win, bool allowChrome) {
    Window r, child;
    int x, y, rx, ry;
    unsigned w, h, bw, depth;
    if (!XGetGeometry(d, win, &r, &x, &y, &w, &h, &bw, &depth) || !XTranslateCoordinates(d, win, root, 0, 0, &rx, &ry, &child))
        return false;
    if (!allowChrome)
        return rx <= COVER_TOL && ry <= COVER_TOL && rx + (int)w >= S.w - COVER_TOL && ry + (int)h >= S.h - COVER_TOL;
    return rx <= MAXIMIZED_GAP && ry <= MAXIMIZED_GAP && rx + (int)w >= S.w - MAXIMIZED_GAP && ry + (int)h >= S.h - MAXIMIZED_GAP &&
           (long long)w * h >= (long long)S.w * S.h * MAXIMIZED_COVER / 100;
}

/* FS_NO unless opaque fullscreen/maximized window covers root and is not -k exempt. -K (class/title) or
   -B borderless fullscreen gives FS_KILL (-K wins over -k); otherwise FS_PAUSE. Maximized windows only pause. */
static int fullscreenState(Window win) {
    unsigned long v[MAX_PROP_ITEMS];
    bool fs = false, maxVert = false, maxHorz = false;
    if (!win || win == root) return FS_NO;

    /* Order by X round-trip cost: cheap state first, class and geometry last. */
    for (int i = 0, n = getProp(win, A[A_STATE], XA_ATOM, v); i < n; i++) {
        fs |= v[i] == A[A_FULLSCREEN];
        maxVert |= v[i] == A[A_MAXVERT];
        maxHorz |= v[i] == A[A_MAXHORZ];
    }
    bool maximized = maxVert && maxHorz;
    bool borderlessKill = matches(win, &killCompBorderless, false); /* class only: a title can contain anything */
    /* -B: borderless games (e.g. osu!lazer) size plain windows to screen without FULLSCREEN state;
       opt-in so a merely large window cannot stop the compositor. */
    if (!fs && !borderlessKill && !maximized) return FS_NO;
    bool killListed = fs && matches(win, &killComp, true); /* -K applies to fullscreen only */
    if (getProp(win, A[A_OPACITY], XA_CARDINAL, v) == 1 && v[0] < OPACITY_OPAQUE) return FS_NO; /* reduced opacity: see-through */
    bool kill = killListed || borderlessKill;
    if (!kill && matches(win, &pauseExempt, false)) return FS_NO;

    /* Borderless/maximized windows may be tiled: allow gaps/borders/panel, require 95% area. */
    if (!coversRoot(win, borderlessKill || (maximized && !fs))) return FS_NO;
    return kill ? FS_KILL : FS_PAUSE;
}

/* Compositor control */
typedef struct { char host[256]; int number, screen; } DisplayId;

static bool parseSmallInt(const char *s, size_t n, int *out) {
    if (!n || n > 9) return false;
    int v = 0;
    for (size_t i = 0; i < n; i++) {
        if (!isdigit((unsigned char)s[i])) return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

/* Split X display into canonical address, display number and screen (missing screen = 0).
   Local ":N", ":N.S" and "unix/:N(.S)" share an empty host; other addresses compare case-insensitively. */
static bool parseDisplay(const char *s, DisplayId *out) {
    if (!s || !*s) return false;
    const char *colon = strrchr(s, ':');
    if (!colon) return false;
    size_t alen = (size_t)(colon - s);
    if (alen >= sizeof out->host) return false;
    for (size_t i = 0; i < alen; i++) out->host[i] = (char)tolower((unsigned char)s[i]);
    out->host[alen] = 0;
    char *slash = strchr(out->host, '/');
    if (!alen || (slash == out->host + 4 && !memcmp(out->host, "unix", 4) && !slash[1])) out->host[0] = 0;

    const char *p = colon + 1, *dot = strchr(p, '.');
    size_t numLen = dot ? (size_t)(dot - p) : strlen(p);
    if (!parseSmallInt(p, numLen, &out->number)) return false;
    out->screen = 0;
    if (dot && !parseSmallInt(dot + 1, strlen(dot + 1), &out->screen)) return false;
    return true;
}

static bool sameDisplayId(const DisplayId *a, const DisplayId *b) {
    return !strcmp(a->host, b->host) && a->number == b->number && a->screen == b->screen;
}

/* Whole /proc/<pid>/environ (NUL-separated), because a compositor's environment can exceed any fixed buffer. */
static char *readProcEnviron(pid_t pid, size_t *lenOut) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/environ", (int)pid);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        if (len + 1 >= cap) {
            size_t nc = cap ? cap * 2 : 4096;
            char *nb = realloc(buf, nc);
            if (!nb) { free(buf); fclose(f); return NULL; }
            buf = nb; cap = nc;
        }
        size_t want = cap - len - 1;
        size_t got = fread(buf + len, 1, want, f);
        len += got;
        if (got < want) break; /* EOF or error: stop before touching the failed stream again */
    }
    bool failed = ferror(f) != 0;
    fclose(f);
    if (failed) { free(buf); return NULL; }
    buf[len] = 0;
    *lenOut = len;
    return buf;
}

/* Does `pid` run on our X display? Same-user compositors on other displays must not be stopped or mistaken for ours. */
static bool sameDisplay(pid_t pid) {
    DisplayId ours;
    const char *display = DisplayString(d);
    if (!parseDisplay(display, &ours)) return false;
    size_t len = 0;
    char *buf = readProcEnviron(pid, &len);
    if (!buf) return false;
    bool same = false;
    for (size_t off = 0; off < len;) {
        const char *p = buf + off;
        size_t left = len - off, slen = strnlen(p, left);
        DisplayId theirs;
        if (slen >= 8 && !memcmp(p, "DISPLAY=", 8) && parseDisplay(p + 8, &theirs) && sameDisplayId(&ours, &theirs)) {
            same = true;
            break;
        }
        if (slen == left) break; /* no NUL terminator after the last entry */
        off += slen + 1;
    }
    free(buf);
    return same;
}

/* Does /proc/<pid> belong to this user, run a live process named `name`, and use our display? */
static bool procMatches(pid_t pid, const char *name) {
    char path[320], line[256]; struct stat st;
    snprintf(path, sizeof path, "/proc/%d", (int)pid);
    if (stat(path, &st) || st.st_uid != getuid()) return false;
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool match = false;
    if (fgets(line, sizeof line, f)) {
        char *lp = strchr(line, '('), *rp = lp ? strrchr(lp, ')') : NULL;
        size_t nameLen = strlen(name);
        match = lp && rp && rp[1] == ' ' && rp[2] != 'Z' && (size_t)(rp - lp - 1) == nameLen && !memcmp(lp + 1, name, nameLen);
    }
    fclose(f);
    return match && sameDisplay(pid);
}

/* A running match, held open by pidfd so signaling cannot hit a reused PID. fd is -1 only if pidfd is unavailable. */
typedef struct { pid_t pid; int fd; } Proc;
typedef struct { Proc *v; int n, cap; } ProcList;

static void procsFree(ProcList *l) {
    for (int i = 0; i < l->n; i++) if (l->v[i].fd >= 0) close(l->v[i].fd);
    free(l->v);
    l->v = NULL; l->n = l->cap = 0;
}

static void procsAdd(ProcList *l, pid_t pid, int fd) {
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 8;
        Proc *nv = realloc(l->v, (size_t)nc * sizeof *nv);
        if (!nv) die("out of memory");
        l->v = nv; l->cap = nc;
    }
    l->v[l->n++] = (Proc){pid, fd};
}

static int openPidfd(pid_t pid) {
#ifdef SYS_pidfd_open
    return (int)syscall(SYS_pidfd_open, pid, 0U);
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

static bool signalProc(const Proc *p, const char *name, int sig) {
#ifdef SYS_pidfd_send_signal
    if (p->fd >= 0) {
        if (syscall(SYS_pidfd_send_signal, p->fd, sig, NULL, 0) == 0) return true;
        if (errno == ESRCH) return false;
        if (errno != ENOSYS) { warn("cannot signal %s (pid %d): %s", name, (int)p->pid, strerror(errno)); return false; }
    }
#endif
    if (!procMatches(p->pid, name)) return false;
    if (kill(p->pid, sig) == 0) return true;
    if (errno == ESRCH) return false;
    warn("cannot signal %s (pid %d): %s", name, (int)p->pid, strerror(errno));
    return false;
}

/* All live processes of this user on our display named `name`, scanned from /proc. */
static void findProcs(const char *name, ProcList *out) {
    DIR *dir = opendir("/proc");
    if (!dir) { warn("cannot scan /proc: %s", strerror(errno)); return; }
    for (struct dirent *e; (e = readdir(dir));) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char *end;
        errno = 0;
        long v = strtol(e->d_name, &end, 10);
        if (errno || *end || v <= 0 || v > INT_MAX) continue;
        pid_t pid = (pid_t)v;
        if (!procMatches(pid, name)) continue;
        int fd = openPidfd(pid);
        if (fd < 0 && errno == ESRCH) continue; /* exited between matching and opening */
        if (fd >= 0) {
#ifdef SYS_pidfd_send_signal
            if (syscall(SYS_pidfd_send_signal, fd, 0, NULL, 0) < 0 && errno == ESRCH) { close(fd); continue; }
#endif
            if (!procMatches(pid, name)) { close(fd); continue; } /* moved or became a mismatch */
        }
        procsAdd(out, pid, fd);
    }
    closedir(dir);
}

static bool anyProc(const char *name) {
    if (!name || !*name) return false;
    ProcList l = {0};
    findProcs(name, &l);
    bool found = l.n > 0;
    procsFree(&l);
    return found;
}

/* Prefix commands (and transparent wrappers) with their short/long options. Unknown options fail to -N guidance
   rather than risking a wrong process name. */
static const struct {
    const char *name, *shortVal, *shortFlag, *longVal, *longOpt, *longFlag;
    bool niceNumber;
} wrappers[] = {
    {"env", "uC", "i0v", "unset,chdir,argv0", "ignore-signal,default-signal,block-signal",
     "ignore-environment,null,debug,info,list-signal-handling,help,version", false},
    {"nice", "n", "", "adjustment", "", "help,version", true},
    {"setsid", "", "cfw", "", "", "fork,wait,ctty,help,version", false},
    {"nohup", "", "", "", "", "help,version", false},
    {"prime-run", "", "", "", "", "", false},
    {"systemd-run", "HMuEp", "tq", "unit,property,setenv,host,machine,description,slice,working-directory,uid,gid,service-type,on-active,on-boot,on-startup,on-unit-active,on-unit-inactive,on-calendar,on-clock,on-timezone,timer-property,path-property,socket-property,service-property,drop-in", "",
     "user,system,scope,transient,wait,collect,quiet,pty,pipe,no-block,no-ask-password,same-dir,send-sighup,watch-bus,allow-stop,check-inhibitors,remain-after-exit,help,version", false},
    {"time", "fo", "apqv", "format,output", "", "append,verbose,portability,quiet,help,version", false},
    {"command", "", "p", "", "", "", false},
    {"exec", "a", "cl", "", "", "", false},
};

static const __typeof__(wrappers[0]) *findWrapper(const char *base) {
    for (int i = 0; i < ARRAY_LEN(wrappers); i++)
        if (!strcmp(base, wrappers[i].name)) return &wrappers[i];
    return NULL;
}

static bool optIn(const char *list, const char *s, size_t n) {
    if (!list || !*list) return false;
    for (const char *p = list;;) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !memcmp(p, s, n)) return true;
        if (!e) return false;
        p = e + 1;
    }
}

static bool isShellSyntax(const char *name) {
    static const char *const words[] = {
        "if", "then", "else", "elif", "fi", "for", "while", "until", "do", "done", "case", "esac", "in",
        "select", "function", "coproc", "eval", "source", ".", "builtin", "trap", "alias", "exec",
        ":", "set", "unset", "export", "readonly", "local", "shift", "return", "exit", "break", "continue",
        "cd", "wait", "jobs", "fg", "bg", "umask", "ulimit", "type", "hash", "test", "[", "echo",
        "printf", "read", "getopts", "!", "{", "}", "[[", "]]",
    };
    for (int i = 0; i < ARRAY_LEN(words); i++)
        if (!strcmp(name, words[i])) return true;
    return false;
}

/* Shells cannot name a compositor: `-C "sh -c '...'"` hides the real process, and -K would stop every shell. */
static bool isShell(const char *name) {
    static const char *const shells[] = {"sh", "bash", "dash", "ash", "ksh", "mksh", "zsh", "fish", "csh", "tcsh"};
    for (int i = 0; i < ARRAY_LEN(shells); i++)
        if (!strcmp(name, shells[i])) return true;
    return false;
}

enum { WORD_OK, WORD_END, WORD_BAD };

/* Next shell word from *pp, with quotes removed into out. Fails closed on expansions, operators, newlines or
   unbalanced quotes. eqPos receives the first unquoted '=', or (size_t)-1. */
static int nextShellWord(const char **pp, char *out, size_t cap, size_t *eqPos) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) { *pp = p; return WORD_END; }
    if (*p == '#') { *pp = p + strlen(p); return WORD_END; } /* comment to end of line */
    if (strchr(";|&<>()\n", *p)) return WORD_BAD;
    size_t n = 0;
    *eqPos = (size_t)-1;
    bool single = false, dbl = false;
#define PUT(c) do { if (n + 1 >= cap) return WORD_BAD; out[n++] = (c); } while (0)
    while (*p) {
        char c = *p;
        if (single) {
            if (c == '\'') { single = false; p++; }
            else { PUT(c); p++; }
            continue;
        }
        if (dbl) {
            if (c == '"') { dbl = false; p++; continue; }
            if (c == '\\') {
                char d = p[1];
                if (!d) return WORD_BAD;
                if (d == '"' || d == '\\' || d == '$' || d == '`') { PUT(d); p += 2; continue; }
                if (d == '\n') { p += 2; continue; }
                PUT(c); p++; continue;
            }
            if (c == '$' || c == '`') return WORD_BAD;
            PUT(c); p++; continue;
        }
        if (c == ' ' || c == '\t') break;
        if (c == '\n' || c == ';' || c == '|' || c == '&' || c == '<' || c == '>' || c == '(' || c == ')' || c == '`' || c == '$') return WORD_BAD;
        if (c == '*' || c == '?' || c == '[' || c == '~' || c == '{' || c == '}') return WORD_BAD; /* unquoted expansion */
        if (c == '\'') { single = true; p++; continue; }
        if (c == '"') { dbl = true; p++; continue; }
        if (c == '\\') {
            if (!p[1]) return WORD_BAD;
            if (p[1] == '\n') { p += 2; continue; }
            PUT(p[1]); p += 2; continue;
        }
        if (c == '=' && *eqPos == (size_t)-1) *eqPos = n;
        PUT(c); p++;
    }
#undef PUT
    if (single || dbl) return WORD_BAD;
    out[n] = 0;
    *pp = p;
    return WORD_OK;
}

static bool isAssignment(const char *tok, size_t eq) {
    if (eq == (size_t)-1 || eq == 0) return false;
    if (!(isalpha((unsigned char)tok[0]) || tok[0] == '_')) return false;
    for (size_t i = 1; i < eq; i++)
        if (!(isalnum((unsigned char)tok[i]) || tok[i] == '_')) return false;
    return true;
}

/* Skip one option word of a wrapper. Consumes its separate value word if it needs one. */
static bool consumeWrapperOpt(const __typeof__(wrappers[0]) *w, const char *tok, const char **pp, char *val, size_t cap) {
    if (tok[0] == '-' && tok[1] == '-') {
        const char *name = tok + 2, *eq = strchr(name, '=');
        size_t n = eq ? (size_t)(eq - name) : strlen(name);
        if (eq) return optIn(w->longVal, name, n) || optIn(w->longOpt, name, n);
        if (optIn(w->longFlag, name, n) || optIn(w->longOpt, name, n)) return true;
        if (!optIn(w->longVal, name, n)) return false;
        size_t dummy;
        return nextShellWord(pp, val, cap, &dummy) == WORD_OK;
    }
    const char *opts = tok + 1;
    if (w->niceNumber && *opts && strspn(opts, "0123456789") == strlen(opts)) return true;
    if (!strcmp(w->name, "env") && !strcmp(tok, "-")) return true;
    if (!*opts) return false;
    for (size_t i = 0; opts[i]; i++) {
        char c = opts[i];
        if (strchr(w->shortVal, c)) {
            if (opts[i + 1]) return true; /* attached value */
            size_t dummy;
            return nextShellWord(pp, val, cap, &dummy) == WORD_OK;
        }
        if (!strchr(w->shortFlag, c)) return false;
    }
    return true;
}

/* Process name for -K and the already-running check: -N, or first command word of -C after assignments,
   wrappers and quoting, basename capped to COMM_LEN; default picom. Shells/complex syntax are refused. */
static bool deriveCompName(const char *cmd, char *out, size_t outSize) {
    size_t cap = strlen(cmd) + 1;
    char *tok = malloc(cap), *val = malloc(cap);
    if (!tok || !val) { free(tok); free(val); die("out of memory"); }
    const char *p = cmd;
    bool have = false, ok = false;
    size_t eq = (size_t)-1;
    for (;;) {
        if (!have) {
            int k = nextShellWord(&p, tok, cap, &eq);
            if (k == WORD_END) break;
            if (k == WORD_BAD) goto done;
        }
        have = false;
        if (isAssignment(tok, eq)) continue;
        const char *slash = strrchr(tok, '/'), *base = slash ? slash + 1 : tok;
        if (!*base) goto done;
        const __typeof__(wrappers[0]) *w = findWrapper(base);
        if (w) {
            for (;;) {
                int k = nextShellWord(&p, tok, cap, &eq);
                if (k != WORD_OK) goto done; /* wrapper with no command */
                if (!strcmp(tok, "--")) break;
                if (tok[0] != '-') { have = true; break; }
                if (!consumeWrapperOpt(w, tok, &p, val, cap)) goto done;
            }
            continue;
        }
        if (isShellSyntax(base)) goto done;
        size_t bn = strlen(base);
        if (bn > COMM_LEN) bn = COMM_LEN;
        snprintf(out, outSize, "%.*s", (int)bn, base);
        int k;
        while ((k = nextShellWord(&p, tok, cap, &eq)) == WORD_OK) {}
        ok = k == WORD_END; /* arguments must not contain unquoted shell syntax */
        break;
    }
done:
    free(tok);
    free(val);
    return ok;
}

static void initCompName(void) {
    if (compProc) { /* -N may be a path: use its basename */
        const char *slash = strrchr(compProc, '/');
        snprintf(compName, sizeof compName, "%.*s", COMM_LEN, slash ? slash + 1 : compProc);
    } else if (compositor && !deriveCompName(compositor, compName, sizeof compName)) {
        compName[0] = 0;
        warn("cannot determine the compositor's process name from -C; use -N (e.g. -N picom) for shells or complex commands");
        return;
    }
    if (isShell(compName)) {
        warn("'%s' is a shell, not the compositor: its process name is unknown, so -K and the already-running check are off (name it with -N, e.g. -N picom)", compName);
        compName[0] = 0;
    }
}

/* Stop compositor for a fullscreen -K window, restart afterwards if it ran or was configured (-C) and absent
   when the game started; skip if running again. Exit wait is asynchronous (updateCompositor). */
static void setCompositor(bool stop) {
    static bool told; /* "nothing to stop" notice: once per run */
    nextCompCheck = 0; /* selection owner may change: recheck on next frame */
    if (stop) {
        if (compState == COMP_STOPPING_RESTART) { compState = COMP_STOPPING; return; } /* cancel pending restart */
        if (compState == COMP_RESTART) { compState = COMP_STOPPED; return; } /* cancel pending restart */
        if (compState != COMP_IDLE && compState != COMP_RESTART_FROM_ABSENT) return;
        compState = COMP_IDLE;
        if (!compName[0]) { /* unknown: nothing can be stopped, and restarting would spawn a second compositor */
            if (!told) warn("-K window is fullscreen, but the compositor's process name is unknown: nothing to stop (see -N)");
            told = true;
            return;
        }
        ProcList procs = {0};
        findProcs(compName, &procs);
        int sent = 0;
        for (int i = 0; i < procs.n; i++)
            if (signalProc(&procs.v[i], compName, SIGTERM)) sent++;
        procsFree(&procs);
        if (!sent) {
            compState = COMP_ABSENT;
            if (!told) warn("-K window is fullscreen, but no process named '%s' of yours is running: nothing to stop (is that the compositor's name? see -N)", compName);
            told = true;
            return;
        }
        compState = COMP_STOPPING;
        compStopUntil = monoSec() + (double)(COMP_EXIT_TRIES * COMP_EXIT_POLL_MS) / 1000.0;
        nextCompPoll = 0;
        info("-K window is fullscreen, stopping %s", compName);
    } else {
        switch (compState) {
        case COMP_STOPPING: compState = COMP_STOPPING_RESTART; nextCompPoll = 0; break;
        case COMP_STOPPING_RESTART: nextCompPoll = 0; break;
        case COMP_RESTART: nextCompPoll = 0; break;
        case COMP_STOPPED: compState = COMP_RESTART; nextCompPoll = 0; break;
        case COMP_ABSENT:
            if (compositor && compName[0]) { compState = COMP_RESTART_FROM_ABSENT; nextCompPoll = 0; }
            else compState = COMP_IDLE;
            break;
        default: break;
        }
    }
}

/* The command used to (re)start the compositor: -C, else -N, else picom. */
static const char *compositorCmd(void) { return compositor ? compositor : compProc ? compProc : "picom"; }

static void startCompositorProcess(void) {
    const char *cmd = compositorCmd();
    spawn(cmd);
    info("restarting %s: %s", compName, cmd);
}

static bool compositorPending(void) {
    return compState == COMP_STOPPING || compState == COMP_STOPPING_RESTART ||
           compState == COMP_RESTART || compState == COMP_RESTART_FROM_ABSENT;
}

/* Advance pending stop/restart without blocking the render loop; polled every COMP_EXIT_POLL_MS. */
static void updateCompositor(double now) {
    if (!compositorPending() || now < nextCompPoll) return;
    nextCompPoll = now + (double)COMP_EXIT_POLL_MS / 1000.0;
    bool running = compName[0] && anyProc(compName);
    if (compState == COMP_STOPPING || compState == COMP_STOPPING_RESTART) {
        if (running) {
            if (now < compStopUntil) return;
            warn("%s did not exit after SIGTERM", compName);
            if (compState == COMP_STOPPING_RESTART) { info("%s is still running, not restarting it", compName); compState = COMP_IDLE; }
            else compState = COMP_STOPPED; /* still running; restart check cancels when leaving fullscreen */
            return;
        }
        info("%s stopped", compName);
        if (compState == COMP_STOPPING) { compState = COMP_STOPPED; return; }
        compState = COMP_RESTART; /* COMP_STOPPING_RESTART falls through to the restart check */
    }
    if (compState == COMP_RESTART || compState == COMP_RESTART_FROM_ABSENT) {
        if (running) { info("%s is running again, not restarting it", compName); compState = COMP_IDLE; return; }
        startCompositorProcess();
        compState = COMP_IDLE;
    }
}

/* Clean shutdown: wait out a pending stop, then restart if owed. */
static void finishCompositor(void) {
    if (compState == COMP_STOPPING || compState == COMP_STOPPING_RESTART) {
        for (int i = 0; i < COMP_EXIT_TRIES && compName[0] && anyProc(compName); i++) poll(NULL, 0, COMP_EXIT_POLL_MS);
        if (compName[0] && anyProc(compName)) { compState = COMP_IDLE; return; } /* still running: don't restart */
        compState = COMP_RESTART;
    }
    if (compState == COMP_ABSENT) compState = compositor && compName[0] ? COMP_RESTART_FROM_ABSENT : COMP_IDLE;
    else if (compState == COMP_STOPPED) compState = COMP_RESTART;
    if (compState == COMP_RESTART || compState == COMP_RESTART_FROM_ABSENT) {
        if (!(compName[0] && anyProc(compName))) startCompositorProcess();
        compState = COMP_IDLE;
    }
}

/* Start -C once stale root pixmap is gone and first shader built (see main), so broken shaders start
   nothing; skip if same-named process already runs. publish() later updates the compositor. */
static void startCompositor(void) {
    if (!compositor || fsKill) return; /* a -K window is already up: its stop (updateFullscreen) comes first */
    if (compName[0] && anyProc(compName)) info("%s is already running, not starting it", compName);
    else spawn(compositor);
}

/* Events and waiting */
static void updateFullscreen(void) {
    unsigned long v[MAX_PROP_ITEMS];
    static int lastState; /* one info line per transition, for checking window rules */
    Window win = getProp(root, A[A_ACTIVE], XA_WINDOW, v) == 1 ? v[0] : 0;
    if (win == root) win = 0; /* some WMs report root when unfocused; don't select input on root (clobbers our mask) */
    if (win != watched) { /* track active window for state changes */
        if (watched) XSelectInput(d, watched, 0);
        if ((watched = win)) XSelectInput(d, win, PropertyChangeMask | StructureNotifyMask);
    }
    int state = fullscreenState(win);
    if (state != lastState) {
        if (state == FS_NO) info("fullscreen/maximized window gone: resuming");
        else {
            char cls[128] = "?";
            XClassHint h = {0};
            if (XGetClassHint(d, win, &h)) {
                snprintf(cls, sizeof cls, "%s", h.res_class ? h.res_class : h.res_name ? h.res_name : "?");
                if (h.res_name) XFree(h.res_name);
                if (h.res_class) XFree(h.res_class);
            }
            info("fullscreen/maximized window %s: %s", cls, state == FS_KILL ? "stopping compositor" : "pausing shader");
        }
        lastState = state;
    }
    fsPaused = state != FS_NO;
    fsKill = state == FS_KILL;
    setCompositor(state == FS_KILL);
}

/* The screen changed (XRandR): rebuild the surface if the root's size did. */
static void updateScreen(void) {
    if (!XGetWindowAttributes(d, root, &wa)) { warn("cannot query root window geometry"); return; }
    if (wa.width == S.w && wa.height == S.h) return;
    surfaceDestroy();
    surfaceCreate(wa.width, wa.height);
    setResolution();
    dirtyFs = true;
}

/* Is monitor blanked by DPMS? No X event for it, so polled. */
static bool screenBlanked(void) { CARD16 level; BOOL on; return hasDpms && DPMSInfo(d, &level, &on) && on && level != DPMSModeOn; }

/* Blank monitor needs no frames: poll once per DPMS_POLL_SEC unless a window/screensaver already pauses us. */
static void updateBlanked(double now) {
    if (fsPaused || saverOn || now < nextDpmsT) return;
    nextDpmsT = now + DPMS_POLL_SEC;
    bool off = screenBlanked();
    if (off != blanked) info("monitor %s", off ? "blanked, pausing" : "on again");
    blanked = off;
}

static void pumpEvents(void) {
    while (XPending(d)) {
        XEvent ev;
        XNextEvent(d, &ev);
        if (ev.type == PropertyNotify) {
            Atom a = ev.xproperty.atom;
            bool relevant = ev.xproperty.window == root
                ? a == A[A_ACTIVE]
                : a == A[A_STATE] || a == A[A_OPACITY] || a == XA_WM_CLASS || a == XA_WM_NAME || a == A[A_NETNAME];
            if (relevant) dirtyFs = true;
        } else if (ev.type == ConfigureNotify || ev.type == DestroyNotify) {
            dirtyFs = true; /* the active window moved, resized or went away */
        } else if (hasRandr && ev.type == rrEvBase + RRScreenChangeNotify) {
            XRRUpdateConfiguration(&ev); dirtyScreen = true;
        } else if (hasSaver && ev.type == ssEvBase + ScreenSaverNotify) {
            int st = ((XScreenSaverNotifyEvent *)&ev)->state;
            bool on = st == ScreenSaverOn || st == ScreenSaverCycle;
            if (on != saverOn) info("screensaver %s", on ? "on, pausing" : "off");
            saverOn = on;
        } else if (hasXfixes && ev.type == xfEvBase + XFixesSelectionNotify) {
            XFixesSelectionNotifyEvent *se = (XFixesSelectionNotifyEvent *)&ev;
            if (se->selection == aCM) setComposited(se->owner != None);
        }
    }
}

/* Subscribe to wake-up sources (root properties, RandR, screensaver, shader edits) and probe DPMS.
   Screensaver events report the server idle timeout (used by xss-lock); hand-started lockers
   (e.g. i3lock) are not active windows, so only DPMS blanking pauses for them. */
static void initEvents(void) {
    int rrErr, dpmsEv, dpmsErr, ssErr, xfErr;
    XSelectInput(d, root, PropertyChangeMask);
    if ((hasRandr = XRRQueryExtension(d, &rrEvBase, &rrErr))) XRRSelectInput(d, root, RRScreenChangeNotifyMask);
    if ((hasSaver = XScreenSaverQueryExtension(d, &ssEvBase, &ssErr))) {
        XScreenSaverInfo si;
        XScreenSaverSelectInput(d, root, ScreenSaverNotifyMask);
        saverOn = XScreenSaverQueryInfo(d, root, &si) && (si.state == ScreenSaverOn || si.state == ScreenSaverCycle); /* may already be on at startup */
    }
    if ((hasXfixes = XFixesQueryExtension(d, &xfEvBase, &xfErr))) {
        XFixesSelectSelectionInput(d, root, aCM, XFixesSetSelectionOwnerNotifyMask | XFixesSelectionWindowDestroyNotifyMask | XFixesSelectionClientCloseNotifyMask);
        setComposited(aCM && XGetSelectionOwner(d, aCM) != None); /* initialize; events keep it current from here on */
    }
    setupWatch(fragFile);
    hasDpms = DPMSQueryExtension(d, &dpmsEv, &dpmsErr) && DPMSCapable(d);
}

/* Sleep until an X event, shader file change, signal, or monoSec() deadline (if `until` >= 0). */
enum { RD_X = 1, RD_WATCH = 2, RD_SIG = 4 }; /* which fds waitEvents() found readable */

static struct timespec waitTimeout(double dt) {
    struct timespec ts = {0};
    if (!(dt > 0)) return ts;
    double whole = floor(dt), frac = (dt - whole) * 1e9;
    if (!(frac >= 0)) frac = 0;
    if (frac >= 1e9) { whole += 1; frac = 0; } /* rounding up must carry, not make tv_nsec == 1e9 */
    if (whole > 1e9) whole = 1e9; /* a deadline decades away is effectively infinite */
    ts.tv_sec = (time_t)whole;
    ts.tv_nsec = (long)frac;
    return ts;
}

static void pollCheck(const struct pollfd pf[3]) {
    if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) die("X server connection lost");
    if (pf[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
        warn("shader file watch lost (reload on save disabled, SIGUSR1 still works)");
        close(ino);
        ino = -1;
    }
    if (pf[2].revents & (POLLERR | POLLHUP | POLLNVAL)) die("signal fd failed");
}

static int waitPoll(struct pollfd pf[3], const struct timespec *timeout) {
    int n;
    do n = ppoll(pf, 3, timeout, NULL); while (n < 0 && errno == EINTR);
    if (n < 0) die("poll: %s", strerror(errno));
    if (!n) return 0;
    pollCheck(pf);
    int mask = 0;
    if (pf[0].revents & POLLIN) mask |= RD_X;
    if (pf[1].revents & POLLIN) mask |= RD_WATCH;
    if (pf[2].revents & POLLIN) mask |= RD_SIG;
    return mask;
}

static int waitEvents(double until) {
    struct pollfd pf[3] = {{ConnectionNumber(d), POLLIN, 0}, {ino, POLLIN, 0}, {sfd, POLLIN, 0}}; /* negative fds are ignored */
    struct timespec zero = {0};
    /* Xlib may already hold queued events (fd won't wake us): zero-timeout poll checks watcher/signal and reports RD_X. */
    if (XPending(d)) return waitPoll(pf, &zero) | RD_X;
    if (until < 0) return waitPoll(pf, NULL);
    double dt = until - monoSec();
    if (dt <= 0) return waitPoll(pf, &zero);
    struct timespec ts = waitTimeout(dt);
    return waitPoll(pf, &ts); /* ppoll, not poll: no ms rounding */
}

/* GL context setup */
typedef GLXContext (*CreateContextAttribsFn)(Display *, GLXFBConfig, GLXContext, Bool, const int *);

/* Prefer 3.3 core context for `cfg`; fall back to default; NULL on failure. */
static GLXContext makeContext(GLXFBConfig cfg) {
    GLXContext c = NULL;
    CreateContextAttribsFn make = (CreateContextAttribsFn)glXGetProcAddress((const GLubyte *)"glXCreateContextAttribsARB");
    if (make) {
        int attrs[] = {GLX_CONTEXT_MAJOR_VERSION_ARB, 3, GLX_CONTEXT_MINOR_VERSION_ARB, 3, GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_CORE_PROFILE_BIT_ARB, None};
        int before = xerrors;
        xerrQuiet = true; /* driver may lack 3.3 core: fall back below */
        c = make(d, cfg, NULL, True, attrs);
        XSync(d, False);
        xerrQuiet = false;
        if (xerrors != before) c = NULL;
    }
    if (!c) c = glXCreateNewContext(d, cfg, GLX_RGBA_TYPE, NULL, True);
    return c;
}

/* GLX config choice */
static int cfgAttr(GLXFBConfig c, int attr) { int v = 0; glXGetFBConfigAttrib(d, c, attr, &v); return v; }

/* Pick pixmap-capable, non-MSAA config matching root depth. Score: 4*single-buffered +
   2*no depth/stencil + same visual as root; penalize SLOW/NON_CONFORMANT configs. Sets fbcfg/fbDbl; dies if none.
   One XGetVisualInfo gives all visual depths, avoiding per-config round trips. */
static void pickConfig(VisualID rootVisual) {
    int n = 0, nvis = 0, best = -1000;
    XVisualInfo tmpl = {0}, *vis = XGetVisualInfo(d, VisualNoMask, &tmpl, &nvis);
    int attrs[] = {GLX_DRAWABLE_TYPE, GLX_PIXMAP_BIT, GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_SAMPLE_BUFFERS, 0, None};
    GLXFBConfig *all = glXChooseFBConfig(d, DefaultScreen(d), attrs, &n);
    for (int i = 0; all && i < n; i++) {
        GLXFBConfig c = all[i];
        VisualID vid = (VisualID)cfgAttr(c, GLX_VISUAL_ID);
        bool fits = false, isRoot = false;
        if (vis) {
            int depth = -1;
            for (int j = 0; j < nvis && depth < 0; j++) if (vis[j].visualid == vid) depth = vis[j].depth;
            fits = depth == wa.depth;
            isRoot = fits && vid == rootVisual;
        } else { /* extremely unlikely; fall back to the old per-config lookup */
            XVisualInfo *vi = glXGetVisualFromFBConfig(d, c);
            fits = vi && vi->depth == wa.depth;
            isRoot = fits && vi && vi->visualid == rootVisual;
            if (vi) XFree(vi);
        }
        if (!fits) continue;
        int dbl = cfgAttr(c, GLX_DOUBLEBUFFER);
        int score = 4 * !dbl + 2 * (!cfgAttr(c, GLX_DEPTH_SIZE) && !cfgAttr(c, GLX_STENCIL_SIZE)) + isRoot;
        int caveat = cfgAttr(c, GLX_CONFIG_CAVEAT);
        if (caveat == GLX_SLOW_CONFIG || caveat == GLX_NON_CONFORMANT_CONFIG) score -= 100;
        if (score > best) { best = score; fbcfg = c; fbDbl = dbl; }
    }
    if (vis) XFree(vis);
    if (all) XFree(all);
    if (!fbcfg) die("no GLX framebuffer config can render into a pixmap of the root's depth");
    info("GLX config 0x%x (%s)", cfgAttr(fbcfg, GLX_FBCONFIG_ID), fbDbl ? "double-buffered, front buffer" : "single-buffered");
}

/* GL setup: config, context, surface, first shader that builds (skip broken candidates), VAO, uniforms. */
static void initGL(void) {
    if (!XGetWindowAttributes(d, root, &wa)) die("cannot read root window attributes");
    pickConfig(XVisualIDFromVisual(wa.visual));
    if (!(ctx = makeContext(fbcfg))) die("cannot create GL context");
    surfaceCreate(wa.width, wa.height); /* makes the context current */
    unsigned np = 0;
    for (int i = 0; i < cands.n && !np; i++) {
        fragFile = cands.v[i];
        np = buildProgram(fragFile);
    }
    if (!np) exit(1); /* buildProgram said why */
    glDisable(GL_DITHER); /* on by default; pointless for a wallpaper that writes final 8-bit colors */
    unsigned vao = 0;
    glGenVertexArrays(1, &vao);
    if (!vao) die("cannot create vertex array");
    glBindVertexArray(vao);
    useProgram(np);
}

/* Options and config */
/* All settings: letter (0: section heading using `help`), config key (NULL: CLI only), arg name, help.
   Drives getopt string, config keys and usage; setOption() interprets letters. */
static const struct { char opt; const char *key, *arg, *help; } options[] = {
    {'f', "shader", "path", "Fragment shader (plain or Shadertoy syntax). Passing a directory randomizes .frags inside on exec"},
    {0, NULL, NULL, "Shader config"},
    {'s', "speed", "x", "Animation speed multiplier (default 1)"},
    {'r', "scale", "x", "Render scale [0.N - 1] (default 1)."},
    {'F', "fps", "n", "Target fps, 0.01 - 1000 (default 30)"},
    {'D', "dynamic_scale", "on|off", "Lower the render scale automatically when the shader cannot keep up (default off)"},
    {'T', "time_wrap", "n", "Wrap shader time back to 0 every n seconds (default: never). A float uniform gets coarse as time grows (steps of 15 ms after 1.5 days, 60 ms after 6); wrapping avoids that, but jumps unless the shader is periodic in n"},
    {0, NULL, NULL, "Window rules"},
    {'k', "fullscreen_pause_exceptions", "class", "Fullscreen and maximized pause exceptions: these windows don't pause the shader (comma-separated; * and ? are wildcards)"},
    {'K', "fullscreen_kill_compositor", "name", "Fullscreen kill compositor: windows whose WM_CLASS or title (WM_NAME) matches; while one is fullscreen the compositor is stopped, and restarted after (comma-separated; * and ? are wildcards)"},
    {'B', "fullscreen_kill_compositor_borderless", "class", "Borderless kill compositor: windows whose WM_CLASS matches and that cover the screen count even without _NET_WM_STATE_FULLSCREEN (games in borderless mode, e.g. osu!lazer)"},
    {'C', "compositor", "cmd", "Compositor command: run at startup and after -K; its first word is the process -K stops, unless -N says otherwise (default: picom)"},
    {'N', "compositor_process", "name", "Compositor process name: what -K stops and the already-running check looks for. Needed when -C starts a shell or a wrapper chrysanth does not know"},
    {0, NULL, NULL, "Program options"},
    {'W', "wrapper", "cmd", "Run chrysanth itself under `env cmd`, e.g. \"DRI_PRIME=1\" or \"prime-run\" (config key: wrapper)"},
    {'c', NULL, "file", "Config file specified (default: ~/.config/chrysanth/chrysanth.conf, else next to binary)"},
    {'q', NULL, "", "Quiet: print only warnings and errors"},
    {'h', NULL, "", "What you're just reading right now... (also --help)"},
};

/* Look up a config key's option letter, or 0 if unknown. */
static int optionForConfigKey(const char *key) {
    for (int i = 0; i < ARRAY_LEN(options); i++)
        if (options[i].key && !strcmp(key, options[i].key)) return options[i].opt;
    return 0;
}

/* Options whose values accumulate as comma-separated lists. */
static bool isListOption(int opt) { return opt == 'k' || opt == 'K' || opt == 'B'; }

/* Where each setting's value came from ("-r", or "scale in chrysanth.conf"), for checkSettings() errors. */
static char *settingSrc[128];
static const char *srcOf(char opt) { return settingSrc[(int)opt] ? settingSrc[(int)opt] : "setting"; }

static double parseNum(const char *s, const char *opt) {
    char *end;
    double v = strtod(s, &end);
    if (end == s || *end || !isfinite(v)) die("bad number for %s: %s", opt, s); /* reject nan/inf: would freeze time or zero frame period */
    return v;
}
static bool parseBool(const char *s, const char *opt) {
    if (!strcasecmp(s, "on") || !strcasecmp(s, "true") || !strcmp(s, "1")) return true;
    if (!strcasecmp(s, "off") || !strcasecmp(s, "false") || !strcmp(s, "0")) return false;
    die("bad boolean for %s: %s (use on or off)", opt, s);
    return false;
}
static char *trim(char *s) { /* in place: drop blanks at both ends */
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && strchr(" \t\r\n", e[-1])) *--e = 0;
    return s;
}

/* Trim in place; optionally strip trailing # comment and one pair of matching quotes.
   List values keep quotes (commas may be inside). Quotes open only at value/item start, so apostrophes
   in unquoted names stay literal; # inside quotes is literal. */
static char *clean(char *s, bool comment, bool unquote) {
    s = trim(s);
    if (comment) {
        bool atItemStart = true, afterQuote = false;
        for (char *p = s; *p;) {
            if (atItemStart && (*p == '"' || *p == '\'')) {
                char *close = strchr(p + 1, *p);
                if (close) { /* skip the quoted item, # and , included */
                    p = close + 1;
                    atItemStart = false;
                    afterQuote = true;
                    continue;
                }
                /* unmatched quote: literal char, trailing comment still strips */
            }
            if (*p == '#' && (atItemStart || afterQuote || p == s || p[-1] == ' ' || p[-1] == '\t')) { *p = 0; break; }
            if (*p == ',') atItemStart = true;
            else if (*p != ' ' && *p != '\t') atItemStart = false;
            afterQuote = false;
            p++;
        }
        s = trim(s);
    }
    size_t n = strlen(s);
    if (unquote && n >= 2 && (s[0] == '"' || s[0] == '\'') && s[n - 1] == s[0]) { s[n - 1] = 0; s++; }
    return s;
}

static char *expandHome(const char *p) { /* ~ and ~/... in the shader path */
    const char *home = getenv("HOME");
    char *out = NULL;
    if (p[0] == '~' && (p[1] == '/' || !p[1]) && home && asprintf(&out, "%s%s", home, p + 1) >= 0) return out;
    return dupStr(p);
}

/* Append non-empty comma-separated items of `val` (modified) to `l`; "" or '' quotes an item
   containing commas; quotes are stripped. */
static void addCsv(StrList *l, char *val) {
    char *p = val;
    while (*p) {
        p += strspn(p, " \t,"); /* leading blanks and empty items */
        if (!*p) break;
        char quote = (*p == '"' || *p == '\'') ? *p++ : 0;
        char *start = p, *end;
        if (quote) {
            char *close = strchr(p, quote);
            end = close ? close : p + strlen(p);
            p = close ? close + 1 : end;
        } else {
            char *comma = strchr(p, ',');
            end = comma ? comma : p + strlen(p);
            p = end;
        }
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--; /* trailing blanks */
        char *tok = dupStrn(start, (size_t)(end - start));
        if (*tok) listAdd(l, tok); else free(tok);
        while (*p && *p != ',') p++; /* anything between a closing quote and the comma */
        if (*p == ',') p++;
    }
}

/* Interpret one setting from config or CLI (`opt` = option letter); `val` may be modified,
   `what` names the source in errors. */
static void setOption(int opt, char *val, const char *what) {
    free(settingSrc[opt]);
    settingSrc[opt] = dupStr(what);
    switch (opt) {
    case 'f': free(shaderPath); shaderPath = expandHome(val); break;
    case 's': speed = parseNum(val, what); break;
    case 'r': scale = scaleMax = parseNum(val, what); break;
    case 'F': fps = parseNum(val, what); break;
    case 'D': dynamicScale = parseBool(val, what); break;
    case 'T': wrapSec = parseNum(val, what); break;
    case 'q': quiet = true; break;
    case 'k': addCsv(&pauseExempt, val); break;
    case 'K': addCsv(&killComp, val); break;
    case 'B': addCsv(&killCompBorderless, val); break;
    case 'C': free(compositor); compositor = dupStr(val); break;
    case 'N': free(compProc); compProc = dupStr(val); break;
    case 'W': free(wrapCmd); wrapCmd = dupStr(val); break;
    }
}

/* Range-check after all settings are read (CLI can override bad config); errors name source.
   parseNum already rejects non-numbers and non-finite values. */
static void checkSettings(void) {
    if (!(scale > 0 && scale <= 1)) die("%s must be in (0, 1], not %g", srcOf('r'), scale);
    if (!(fps >= FPS_MIN && fps <= FPS_MAX)) die("%s must be in [%g, %g], not %g", srcOf('F'), FPS_MIN, FPS_MAX, fps);
    if (!(fabs(speed) <= SPEED_MAX)) die("%s must be in [-%g, %g], not %g", srcOf('s'), SPEED_MAX, SPEED_MAX, speed);
    if (!(wrapSec >= 0)) die("%s must not be negative, not %g", srcOf('T'), wrapSec);
}

/* Read `key = value` config file (see chrysanth.conf, README.md); CLI overrides values
   and appends lists. NULL path is a no-op. */
static void loadConfig(const char *path, bool mustExist) {
    if (!path) return;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY); /* nonblocking: explicit FIFOs must not hang */
    if (fd < 0) {
        if (mustExist) die("%s: %s", path, strerror(errno));
        return;
    }
    struct stat st;
    if (fstat(fd, &st)) {
        int e = errno;
        close(fd);
        if (mustExist) die("%s: %s", path, strerror(e));
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        if (mustExist) die("%s: is a directory", path);
        return;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        if (mustExist) die("%s: not a regular file", path);
        return;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        int e = errno;
        close(fd);
        if (mustExist) die("%s: %s", path, strerror(e));
        return;
    }
    if (!getenv("CHRYSANTH_SKIP_CONFIG_LOG")) info("config: %s", path);
    const char *base = strrchr(path, '/'); /* report basename: long path prefix is noise */
    base = base ? base + 1 : path;
    char *line = NULL; size_t cap = 0; int ln = 0;
    for (;;) {
        errno = 0;
        if (getline(&line, &cap, f) == -1) break;
        ln++;
        char *s = trim(line), *eq = strchr(s, '=');
        if (!*s || *s == '#' || *s == ';') continue;
        if (!eq) { warn("%s:%d: expected key = value", path, ln); continue; }
        *eq = 0;
        char *key = trim(s), what[64];
        int opt = optionForConfigKey(key);
        if (!opt) { warn("%s:%d: unknown key '%s'", path, ln, key); continue; }
        char *val = clean(eq + 1, true, !isListOption(opt)); /* lists keep quotes around commas */
        if (!*val) { warn("%s:%d: empty value for '%s'", path, ln, key); continue; }
        snprintf(what, sizeof what, "%.40s in %.15s", key, base);
        if (opt == 'f' && val[0] != '/' && val[0] != '~') { /* resolve relative shader path against config file */
            const char *slash = strrchr(path, '/');
            if (slash) {
                char *abs = NULL;
                if (asprintf(&abs, "%.*s/%s", (int)(slash - path), path, val) < 0) die("out of memory");
                setOption(opt, abs, what);
                free(abs);
                continue;
            }
        }
        setOption(opt, val, what);
    }
    if (ferror(f)) die("%s: read error: %s", path, strerror(errno ? errno : EIO));
    free(line);
    fclose(f);
}

static ssize_t exePath(char *buf, size_t size) { /* binary path, NUL-terminated in buf; <= 0 on failure */
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n > 0) buf[n] = 0;
    return n;
}

/* Return `p` if it names a readable regular file, else free it and return NULL. */
static char *readablePath(char *p) {
    struct stat st;
    if (p && (stat(p, &st) || !S_ISREG(st.st_mode) || access(p, R_OK))) { free(p); return NULL; }
    return p;
}

/* Default config: $XDG_CONFIG_HOME/chrysanth/chrysanth.conf (else ~/.config/...), then
   chrysanth.conf next to the binary (checkout works as-is); NULL if neither. */
static char *defaultConfigPath(void) {
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char exe[EXE_PATH_MAX], *slash, *p = NULL;
    if (xdg && *xdg) { if (asprintf(&p, "%s/chrysanth/chrysanth.conf", xdg) < 0) p = NULL; }
    else if (home && *home) { if (asprintf(&p, "%s/.config/chrysanth/chrysanth.conf", home) < 0) p = NULL; }
    p = readablePath(p);
    if (!p && exePath(exe, sizeof exe) > 0 && (slash = strrchr(exe, '/'))) {
        *slash = 0;
        if (asprintf(&p, "%s/chrysanth.conf", exe) < 0) p = NULL;
        p = readablePath(p);
    }
    return p;
}

/* Shader selection and wrapper */
/* Shader path may be a directory: collect non-hidden .frag regular files (after symlinks),
   random candidate first; initGL() picks the first that compiles. */
static void resolveShader(void) {
    struct stat st;
    if (stat(shaderPath, &st) || !S_ISDIR(st.st_mode)) { listAdd(&cands, shaderPath); return; }

    DIR *dir = opendir(shaderPath);
    if (!dir) die("%s: %s", shaderPath, strerror(errno));
    for (struct dirent *e; (e = readdir(dir));) {
        size_t n = strlen(e->d_name); char *path;
        if (e->d_name[0] == '.' || n <= 5 || strcasecmp(e->d_name + n - 5, ".frag")) continue;
        if (asprintf(&path, "%s/%s", shaderPath, e->d_name) < 0) die("out of memory");
        if (stat(path, &st) || !S_ISREG(st.st_mode)) { free(path); continue; }
        listAdd(&cands, path);
    }
    closedir(dir);
    if (!cands.n) die("no .frag files in %s", shaderPath);

    srandom((unsigned)time(NULL) ^ ((unsigned)getpid() << 16));
    int j = (int)(random() % cands.n);
    const char *tmp = cands.v[0]; cands.v[0] = cands.v[j]; cands.v[j] = tmp;
    info("%s: %d shader%s, starting with %s", shaderPath, cands.n, cands.n == 1 ? "" : "s", cands.v[0]);
}

/* Re-exec as `env <wrapper> <self> <args>` so DRI_PRIME=1, prime-run, nice, etc. apply before GL/X.
   CHRYSANTH_WRAPPED marks the second run (it rereads config and would loop). */
static void applyWrapper(int argc, char **argv) {
    if (getenv("CHRYSANTH_WRAPPED")) { /* second run: config was already read/announced by first */
        unsetenv("CHRYSANTH_WRAPPED");
        unsetenv("CHRYSANTH_SKIP_CONFIG_LOG");
        return;
    }
    if (!wrapCmd) return;
    char exe[EXE_PATH_MAX], *script = NULL;
    if (exePath(exe, sizeof exe) <= 0 || asprintf(&script, "exec env %s \"$@\"", wrapCmd) < 0) die("cannot apply wrapper");
    info("wrapper: env %s", wrapCmd);
    setenv("CHRYSANTH_WRAPPED", "1", 1);
    setenv("CHRYSANTH_SKIP_CONFIG_LOG", "1", 1); /* don't announce config twice */
    /* sh -c script sh exe args...: "$@" = exe + original arguments */
    char *nv[argc + 6];
    int n = 0;
    nv[n++] = "sh"; nv[n++] = "-c"; nv[n++] = script; nv[n++] = "sh"; nv[n++] = exe;
    for (int i = 1; i < argc; i++) nv[n++] = argv[i];
    nv[n] = NULL;
    execv("/bin/sh", nv);
    die("/bin/sh: %s", strerror(errno));
}

/* Command line and main */
static const struct option longOpts[] = {{"help", no_argument, NULL, 'h'}, {NULL, 0, NULL, 0}};

static void usage(FILE *f, bool full) {
    bool color = isatty(fileno(f));
    const char *green = color ? "\033[1;32m" : "", *cyan = color ? "\033[1;36m" : "";
    const char *yellow = color ? "\033[33m" : "", *reset = color ? "\033[0m" : "";
    fprintf(f, "%suse:%s chrysanth %s-f%s %sshader.frag|dir/%s %s[options]%s\n", green, reset, cyan, reset, yellow, reset, yellow, reset);
    if (!full) { fprintf(f, "See 'chrysanth -h' (or --help) for options.\n"); return; }
    for (int i = 0; i < ARRAY_LEN(options); i++) {
        if (options[i].opt) fprintf(f, "  %s-%c%s %s%-5s%s %s\n", cyan, options[i].opt, reset, yellow, options[i].arg, reset, options[i].help);
        else fprintf(f, "\n%s\n", options[i].help);
    }
    fprintf(f, "\nSee README.md for more details\n");
}

/* Read config file then CLI on top. Exits on -h, bad option, missing shader. */
static void readSettings(int argc, char **argv) {
    char optString[2 * ARRAY_LEN(options) + 1] = "", *o = optString; /* the getopt string: each letter, then ':' if it takes an argument */
    for (int i = 0; i < ARRAY_LEN(options); i++)
        if (options[i].opt) o += sprintf(o, "%c%s", options[i].opt, *options[i].arg ? ":" : "");

    /* Config first so CLI overrides. Find -c before real pass; handle -h/-q now so help
       works with a broken config and "config:" obeys -q. */
    const char *cfgPath = NULL;
    opterr = 0;
    for (int c; (c = getopt_long(argc, argv, optString, longOpts, NULL)) != -1;) {
        if (c == 'c') cfgPath = optarg;
        else if (c == 'q') quiet = true;
        else if (c == 'h') { usage(stdout, true); exit(0); }
    }
    opterr = 1;
    optind = 0; /* 0: restart getopt in glibc and musl, including argv reordering state */
    char *defPath = cfgPath ? NULL : defaultConfigPath();
    loadConfig(cfgPath ? cfgPath : defPath, cfgPath != NULL);
    free(defPath);

    for (int c; (c = getopt_long(argc, argv, optString, longOpts, NULL)) != -1;) {
        switch (c) {
        case 'c': case 'h': break; /* handled above */
        case '?': usage(stderr, false); exit(1);
        default: setOption(c, optarg, (char[]){'-', (char)c, 0}); /* every other option is a setting */
        }
    }
    if (!shaderPath) { usage(stderr, false); exit(1); }
}

int main(int argc, char **argv) {
    readSettings(argc, argv);
    checkSettings();
    applyWrapper(argc, argv);
    initCompName(); /* after the wrapper's re-exec, so that its notice is printed once */
    info("window rules: %d pause exceptions, %d kill compositor, %d borderless kill", pauseExempt.n, killComp.n, killCompBorderless.n);
    resolveShader();

    setupSignals();
    openDisplay();
    /* takeOverRoot() before creating any X resource (see there). Broken shader exits in initGL()
       before the startup compositor; startCompositor() runs only once GL and a shader are up. */
    takeOverRoot();
    initGL();
    initEvents();
    updateFullscreen(); /* before startCompositor: a -K window already up must stop it, not have it started first */
    startCompositor();

    /* shader time accumulates frame by frame; pauses add nothing */
    double shaderT = 0, lastNow = -1; unsigned long frameNo = 0;
    int ready = RD_WATCH | RD_SIG; /* fds waitEvents() found ready: only drain those */

    while (!quitFlag) {
        pumpEvents();
        if (ready & RD_WATCH) drainWatch();
        if (ready & RD_SIG) drainSignals();
        if (quitFlag) break;
        if (dirtyScreen) { dirtyScreen = false; updateScreen(); }
        if (reloadFlag) { reloadFlag = false; reloadShader(); }
        if (dirtyFs) { dirtyFs = false; updateFullscreen(); }

        double now = monoSec();
        updateBlanked(now);
        updateComposited(now);
        updateCompositor(now);
        bool compPending = compositorPending();
        /* Paused: sleep until X event, file change or signal; also wake for DPMS check when only blanked,
           or compositor poll. First frame after pause is due immediately. */
        if (fsPaused || saverOn || blanked) {
            lastNow = -1; nextT = 0;
            double wake = -1;
            if (compPending) wake = nextCompPoll;
            else if (!fsPaused && !saverOn) wake = nextDpmsT;
            ready = waitEvents(wake);
            continue;
        }
        /* Static shader: sleep until surface/program changes or a pending check. */
        if (dynKind == DYN_NONE && S.announced && !needRender) {
            lastNow = -1; nextT = 0;
            double wake = -1;
            if (compPending) wake = nextCompPoll;
            else if (!hasXfixes) wake = nextCompCheck;
            ready = waitEvents(wake);
            continue;
        }
        /* Not due yet: sleep, waking for events, reloads and checks. */
        if (now < nextT) {
            double wake = nextT;
            if (compPending && nextCompPoll < wake) wake = nextCompPoll;
            if (!hasXfixes && nextCompCheck < wake) wake = nextCompCheck;
            ready = waitEvents(wake);
            continue;
        }

        double period = 1.0 / fps, real = lastNow < 0 ? period : now - lastNow;
        double dt = fmin(real, fmax(STALL_MIN_SEC, STALL_PERIODS * period)); /* cap dt after stall: animate on, no jump */
        if (lastNow >= 0) shaderT += dt * speed; /* the first frame, and the first after a pause, must not advance time */
        if (wrapSec > 0 && fabs(shaderT) >= wrapSec) shaderT = fmod(shaderT, wrapSec); /* -T keeps float uniform precision on long runs */
        lastNow = now;
        double r0 = monoSec();
        renderFrame(shaderT, dt, frameNo++);
        publish();
        needRender = false;
        double after = monoSec();
        adaptScale(after - r0, period, after);
        /* iDate changes once a second; other inputs follow fps */
        if (dynKind == DYN_DATE) period = fmax(period, 1.0);
        /* Absolute deadlines keep rate steady; if >1 frame behind (or first after pause), resync without catch-up burst. */
        nextT += period;
        if (after - nextT > period) nextT = after + period;
        ready = RD_WATCH | RD_SIG; /* also check signals and reloads during overload */
    }

    /* Save last frame as still; live pixmap dies with our connection. */
    leaveStill();
    finishCompositor(); /* after leaveStill so restarted picom finds wallpaper; never leave desktop without picom */
    surfaceDestroy();
    glXDestroyContext(d, ctx);
    XCloseDisplay(d);
    return 0;
}
