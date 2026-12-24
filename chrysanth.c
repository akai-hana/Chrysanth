/* ~>[^=-| chrysanth.c >-***<> */
/* X11 shader render wallpaper
 *
 * The shader renders directly into the X11 root background's GLX pixmap.
 * Rendering pauses while an opaque fullscreen/maximized window covers the
 * root, while the X screensaver is on, and while DPMS has the monitor blanked.
 *
 * Layout (in file order): constants and state, process/X11 helpers, shaders,
 * surface and rendering, root wallpaper, window rules, compositor control,
 * events and waiting, GL setup, options/config, shader selection/wrapper,
 * command line and main loop.
 */

#define _GNU_SOURCE
#define GL_GLEXT_PROTOTYPES 1
#include <ctype.h>
#include <errno.h>
#include <fnmatch.h>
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

/* Diagnostics go to stderr with a "chrysanth: " prefix. warn() reports
 * failures, info() reports routine activity and is silenced by -q, and die()
 * reports a fatal error and exits with status 1. warn() carries the printf
 * format check; info() and die() inherit it through their expansions. */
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

/* ===== Settings (filled from the config file and command line) ===== */
static char *shaderPath; /* -f: shader file or directory of .frag files */
static char *compositor; /* -C: compositor command */
static char *wrapCmd;    /* -W: wrapper command to re-exec ourselves under */
static double speed = 1.0, scale = 1.0, scaleMax = 1.0, fps = 30.0; /* doubles so no setting overflows a float on the way in (see checkSettings) */
static double wrapSec;     /* -T: wrap shader time to 0 after this many seconds; 0: never */
static bool dynamicScale;  /* -D: lower the render scale automatically when the shader cannot keep up */
static StrList pauseExempt;       /* -k: WM_CLASS names whose fullscreen windows don't pause the shader */
static StrList killComp;          /* -K: WM_CLASS/title names whose fullscreen windows stop the compositor */
static StrList killCompBorderless; /* -B: WM_CLASS names detected as fullscreen from geometry alone */
static char *compProc;     /* -N: compositor process name when it cannot be guessed from -C */
static char compName[64] = "picom"; /* process -K stops and the already-running check looks for: -N, else guessed from -C (see initCompName); empty: unknown, both off */

/* ===== Runtime state ===== */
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
static bool hasSaver, saverOn; /* usable / screensaver is on: the idle timeout (xset s) struck, which is also what xss-lock locks on */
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

static bool compAbsent, compKilled; /* -K window up but no compositor running / we stopped it and owe a restart */
static bool compStopPending, compStartPending; /* SIGTERM sent, awaiting exit / start again once it is gone */
static double compStopUntil, nextCompPoll; /* when to stop waiting for exit / when to check /proc again */

/* Everything whose size depends on the screen resolution. */
static struct Surface {
    int w, h, rw, rh; /* root size, render size (root * scale) */
    bool announced;   /* the root properties already point at pm (see publish) */
    Pixmap pm;
    GLXPixmap gp;     /* the GLX pixmap wrapping pm */
    unsigned fbo, rb; /* offscreen target when rendering below full size; 0: the shader renders straight into the pixmap */
} S;

/* ===== Process and X11 helpers ===== */
static double monoSec(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* Run a shell command in the background; it is never waited for (SIGCHLD is ignored). */
static void spawn(const char *cmd) {
    pid_t pid = fork();
    if (pid < 0) { warn("cannot start %s: %s", cmd, strerror(errno)); return; }
    if (pid) return;
    sigprocmask(SIG_SETMASK, &origMask, NULL); /* blocked mask and ignored SIGCHLD both survive exec */
    signal(SIGCHLD, SIG_DFL);
    setsid(); /* own session/process group: Ctrl-C or a terminal hangup must not take the compositor down */
    /* -W may set DRI_PRIME for our shader. A child that picks its own GPU must not inherit it: picom's EGL backend has no EGL_KHR_image_pixmap
       and its GLX backend no GLX_EXT_texture_from_pixmap on the iGPU, so it would exit at startup. A compositor command that wants a GPU sets it itself. */
    unsetenv("DRI_PRIME");
    /* No terminal input or stdout pipe; stderr stays so a compositor that fails at startup can say why. */
    if (!freopen("/dev/null", "r", stdin)) { /* best effort */ }
    if (!freopen("/dev/null", "w", stdout)) { /* best effort */ }
    if (d) close(ConnectionNumber(d)); /* not CLOEXEC on every libX11: the compositor must not keep our X client alive */
    execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
    warn("cannot run %s: %s", cmd, strerror(errno));
    _exit(127);
}

/* X errors are never fatal (windows vanish mid-query, GLX probing may fail): count them for setup to compare, and print the first MAX_XERRORS_SHOWN.
   BadWindow is the everyday result of asking about a window that just closed: neither counted nor printed, so it doesn't use up the print budget. */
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

static void drainSignals(void) {
    struct signalfd_siginfo si;
    while (read(sfd, &si, sizeof si) == (ssize_t)sizeof si) {
        if (si.ssi_signo == SIGUSR1) reloadFlag = true;
        else quitFlag = true; /* SIGINT, SIGTERM, SIGHUP */
    }
}

/* Block the handled signals and read them from a signalfd, so a signal arriving between a flag check and the poll just makes the fd readable
   and cannot be missed. No signal handlers run. */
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
    root = DefaultRootWindow(d);
    XInternAtoms(d, atomNames, A_COUNT, False, A);
    char cm[32];
    snprintf(cm, sizeof cm, "_NET_WM_CM_S%d", DefaultScreen(d)); /* the compositor selection: one per screen */
    aCM = XInternAtom(d, cm, False);
}

/* Copy the items of a 32-bit window property of type `type` (at most MAX_PROP_ITEMS) into out[]. Returns how many, or 0 if absent/another type. */
static int getProp(Window w, Atom a, Atom type, unsigned long out[MAX_PROP_ITEMS]) {
    Atom t; int fmt; unsigned long n = 0, left; unsigned char *p = NULL;
    if (XGetWindowProperty(d, w, a, 0, MAX_PROP_ITEMS, False, type, &t, &fmt, &n, &left, &p) != Success) return 0;
    if (fmt == 32 && t == type && n) memcpy(out, p, n * sizeof *out); else n = 0;
    if (p) XFree(p);
    return (int)n;
}

/* ===== Shaders ===== */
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

/* One oversized triangle from gl_VertexID, no vertex buffers: (-1,-1), (3,-1), (-1,3). It covers the viewport and is clipped, so no pixel is shaded twice along a quad's seam. */
static const char *fullscreenVert =
    "#version 330 core\n"
    "void main() {\n"
    "    gl_Position = vec4(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0, 0.0, 1.0);\n"
    "}\n";

/* The uniforms we know about. `name`: the Shadertoy name (declared for Shadertoy shaders that lack it); `alias`: the name plain shaders use instead (looked up first). */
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

/* the first occurrence of `word` at or after `p` that is a whole identifier (not part of a longer one), or NULL; `src` is the start of the text */
static const char *findWord(const char *src, const char *p, const char *word) {
    for (p = strstr(p, word); p; p = strstr(p + 1, word))
        if (!(p > src && isIdent(p[-1])) && !isIdent(p[strlen(word)])) return p;
    return NULL;
}

/* blanks the comments of `s` in place: their characters become spaces, newlines stay. What is left can be searched for keywords without matching commented-out
   code, and every offset and line number is unchanged. */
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

/* does `src` (comments blanked) already declare `name` as a uniform? The statement the identifier sits in, back to the previous ; { or } (or the start of the text), must
   contain the word `uniform`. That covers a declaration split over several lines, and one sharing its line with other code (`uniform float a; float b = iTime;` declares
   no iTime). `name` must be a whole identifier: `uniform float iTimeDelta;` does not declare iTime. */
static bool declares(const char *src, const char *name) {
    for (const char *p = findWord(src, src, name); p; p = findWord(src, p + 1, name)) {
        const char *st = p, *u;
        while (st > src && !strchr(";{}", st[-1])) st--;
        u = findWord(st, st, "uniform");
        if (u && u < p) return true;
    }
    return false;
}

/* true if the author's #version line selects GLES (a Shadertoy WebGL export often carries one), which this desktop GL context cannot compile as is */
static bool esVersion(const char *v) {
    /* #version <number> [profile]: only "es" is GLES, and GLES 1.00 (100) predates the profile token. Parse tokens, so a comment after them cannot confuse it. */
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

/* #extension directives must precede every declaration, so move them above the injected uniforms (a Shadertoy shader may have one).
   Their original lines are blanked in `body`, keeping every line number intact. */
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

/* Plain shaders pass through unchanged; Shadertoy shaders (mainImage, no main) get the Shadertoy uniforms and a main() wrapper.
   *channels reports whether iChannel inputs are used. Detection scans a comment-blanked copy, so commented-out code counts for nothing. */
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
    /* The context is desktop GL 3.3 core: a GLES #version (Shadertoy's WebGL export) must become a desktop one, or the injected uniforms
       would need a precision statement. Precision qualifiers are valid (and ignored) in desktop GLSL. */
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

/* returns 0 (after printing the log) instead of exiting, so a reload can fail safely */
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
    /* Which inputs can change the output? If only iDate is live, one frame per second is enough; if nothing is live, one frame per surface/program. */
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

/* Make np the running program and delete the old one (glDeleteProgram ignores 0 at startup). */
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

/* Watch the shader's directory rather than the file: editors usually replace the file on save. */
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
    char buf[4096] __attribute__((aligned(8))); ssize_t n;
    while (ino >= 0 && (n = read(ino, buf, sizeof buf)) > 0)
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *e = (struct inotify_event *)p;
            if (e->len && !strcmp(e->name, watchName)) reloadFlag = true;
            p += sizeof *e + e->len;
        }
}

/* ===== Surface and rendering ===== */
/* Below full size: render to an RGBA8 offscreen target, then upscale into the pixmap. RGBA8 is guaranteed renderable by GL; RGB8 is not. */
static void fboCreate(void) {
    glGenRenderbuffers(1, &S.rb);
    glGenFramebuffers(1, &S.fbo);
    glBindRenderbuffer(GL_RENDERBUFFER, S.rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, S.rw, S.rh);
    glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, S.rb);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) die("framebuffer incomplete (status 0x%x)", status);
}

static void fboDestroy(void) {
    if (S.fbo) { glDeleteFramebuffers(1, &S.fbo); glDeleteRenderbuffers(1, &S.rb); S.fbo = S.rb = 0; }
}

/* Recreate the offscreen target when rendering below full size; otherwise render straight to the pixmap. */
static void fboRefresh(void) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    fboDestroy();
    if (S.rw != S.w || S.rh != S.h) fboCreate();
}

/* Bind the root pixmap and configure its draw buffer and viewport. */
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
    if (S.fbo) { /* a GLX pixmap has the same orientation as a window (row 0 at the bottom): no flip needed */
        glBindFramebuffer(GL_READ_FRAMEBUFFER, S.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, S.rw, S.rh, 0, 0, S.w, S.h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    glXWaitGL(); /* make what GL drew visible to the X server (it waits for GL to finish, no glFinish needed) */
}

/* ===== Root wallpaper ===== */
/* Set a root pixmap property (_XROOTPMAP_ID or ESETROOT_PMAP_ID) to `pm`. */
static void setPmapProp(Atom prop, Pixmap pm) {
    XChangeProperty(d, root, prop, XA_PIXMAP, 32, PropModeReplace, (unsigned char *)&pm, 1);
}

/* An EWMH compositor (picom, ...) hides the root window's own contents. Rewriting _XROOTPMAP_ID makes it repaint the root, so per-frame
   XClearWindow (a full-screen copy in the X server) is unnecessary. XFIXES reports ownership changes; without it, poll once a second. */
static void setComposited(bool on) {
    if (on == composited) return;
    composited = on;
    info("compositor %s: %s the root every frame", on ? "detected" : "gone", on ? "not clearing" : "clearing");
    /* a compositor that just started needs one PropertyNotify to pick up an already rendered (e.g. static) frame; without one, clear the root once */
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

/* Make the frame visible. When a compositor is running, _XROOTPMAP_ID is rewritten every frame on purpose: GL rendering raises no damage event for picom,
   but a PropertyNotify on it makes picom repaint the root, even when the value is identical. Without one, only the initial property write is needed and
   XClearWindow puts the new frame on screen. ESETROOT_PMAP_ID only has to exist and match (takeOverRoot checks it), so it is written once per surface, with
   the background pixmap, which also only changes when the surface is recreated. */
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

/* On a clean exit, copy the last frame into a pixmap that outlives us (RetainPermanent, like Esetroot and feh) and point the root properties at it; the live pixmap
   dies with our connection. The next wallpaper setter, or our next start (takeOverRoot), frees it with XKillClient. */
static void leaveStill(void) {
    if (!S.pm || !S.announced) return; /* nothing was drawn on this surface yet (quit before the first frame, or right after a resize): a new pixmap's contents are undefined, so the wallpaper stays as it is */
    glFinish(); glXWaitGL();
    Pixmap still = XCreatePixmap(d, root, S.w, S.h, wa.depth);
    GC gc = XCreateGC(d, still, 0, NULL);
    XCopyArea(d, S.pm, still, gc, 0, 0, S.w, S.h, 0, 0);
    XFreeGC(d, gc);
    XSetWindowBackgroundPixmap(d, root, still);
    setPmapProp(A[A_ROOTPMAP], still);
    setPmapProp(A[A_ESETPMAP], still);
    XClearWindow(d, root);
    XSetCloseDownMode(d, RetainPermanent);
    XSync(d, False);
}

/* Single instance: kill the client that owns the current root pixmap (a previous run, or a wallpaper setter that left one behind), then clear the stale properties.
   Only when _XROOTPMAP_ID and ESETROOT_PMAP_ID agree (the Esetroot convention): a lone _XROOTPMAP_ID may point at something else.
   It has to run before this connection creates any X resource: ids are reused, so after an instance that was killed outright (SIGKILL, a crash) the id left behind
   can be the very one our own first pixmap gets, and XKillClient on it would kill us ("X connection broken"). */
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

/* ===== Window rules ===== */
/* Is `s` one of the items of `l`? Items containing * or ? are fnmatch globs (so `\` quotes); others match exactly.
   Patterns suit names that vary, like Steam's steam_app_* or a title carrying a document name or score. */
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

/* Does `win` cover the root? allowChrome tolerates WM borders/gaps and a panel, but then also requires MAXIMIZED_COVER of the root's area. */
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

/* FS_NO unless the window is fullscreen or maximized, opaque, covers the whole root, and is not on the -k list: then FS_PAUSE, or FS_KILL
   when a fullscreen window is on the -K list (by WM_CLASS or title; -K wins over -k) or is a -B borderless game. Maximized windows only
   pause: e.g. listing a browser in -K must not stop the compositor when it is merely maximized. */
static int fullscreenState(Window win) {
    unsigned long v[MAX_PROP_ITEMS];
    bool fs = false, maxVert = false, maxHorz = false;
    if (!win || win == root) return FS_NO;

    /* Order checks by X round-trip cost: most windows stop at the first, class matching and geometry come last. */
    for (int i = 0, n = getProp(win, A[A_STATE], XA_ATOM, v); i < n; i++) {
        fs |= v[i] == A[A_FULLSCREEN];
        maxVert |= v[i] == A[A_MAXVERT];
        maxHorz |= v[i] == A[A_MAXHORZ];
    }
    bool maximized = maxVert && maxHorz;
    bool borderlessKill = matches(win, &killCompBorderless, false); /* class only: a title can contain anything */
    /* Games in borderless mode (osu!lazer's default) size a plain window to the screen without _NET_WM_STATE_FULLSCREEN. Only -B opts
       into geometry-only detection; other windows still need the EWMH state, so a merely large window cannot stop the compositor. */
    if (!fs && !borderlessKill && !maximized) return FS_NO;
    bool killListed = fs && matches(win, &killComp, true); /* -K is for fullscreen windows only */
    if (getProp(win, A[A_OPACITY], XA_CARDINAL, v) == 1 && v[0] < OPACITY_OPAQUE) return FS_NO; /* reduced opacity: see-through */
    bool kill = killListed || borderlessKill;
    if (!kill && matches(win, &pauseExempt, false)) return FS_NO;

    /* Borderless games and maximized windows are still tiled by the WM: allow gaps/borders and a bar, but require 95% area. */
    if (!coversRoot(win, borderlessKill || (maximized && !fs))) return FS_NO;
    return kill ? FS_KILL : FS_PAUSE;
}

/* ===== Compositor control ===== */
/* Split an X display name into address and screen number (missing screen is 0): ":0" and ":0.0" name the same screen. */
static bool displayParts(const char *s, char *addr, size_t size, int *screen) {
    const char *colon = strrchr(s, ':');
    if (!colon) return false;
    *screen = 0;
    size_t n = strlen(s);
    const char *dot = strrchr(colon, '.');
    if (dot && dot[1] && strspn(dot + 1, "0123456789") == strlen(dot + 1)) { *screen = atoi(dot + 1); n = (size_t)(dot - s); }
    snprintf(addr, size, "%.*s", (int)n, s);
    return true;
}

/* true if `pid` runs on the display we are connected to: a compositor of the same user on another X server must not be stopped or mistaken for ours */
static bool sameDisplay(pid_t pid) {
    char path[64], buf[8192], ours[256], theirs[256];
    int ourScreen, theirScreen;
    const char *display = DisplayString(d);
    if (!display || !displayParts(display, ours, sizeof ours, &ourScreen)) return false;
    snprintf(path, sizeof path, "/proc/%d/environ", (int)pid);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    for (const char *p = buf; p < buf + n; p += strlen(p) + 1)
        if (!strncmp(p, "DISPLAY=", 8) && displayParts(p + 8, theirs, sizeof theirs, &theirScreen) &&
            !strcmp(ours, theirs) && ourScreen == theirScreen)
            return true;
    return false;
}

/* Does /proc/<pid> belong to this user, run a live process named `name`, and use our display? */
static bool procMatches(const char *pid, const char *name) {
    char path[320], line[256]; struct stat st;
    snprintf(path, sizeof path, "/proc/%s", pid);
    if (stat(path, &st) || st.st_uid != getuid()) return false;
    snprintf(path, sizeof path, "/proc/%s/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool match = false;
    if (fgets(line, sizeof line, f)) {
        char *lp = strchr(line, '('), *rp = lp ? strrchr(lp, ')') : NULL;
        size_t nameLen = strlen(name);
        match = lp && rp && rp[1] == ' ' && rp[2] != 'Z' && (size_t)(rp - lp - 1) == nameLen && !memcmp(lp + 1, name, nameLen);
    }
    fclose(f);
    return match && sameDisplay((pid_t)atoi(pid));
}

/* Up to `max` pids of this user's live processes on our display named `name`, from /proc/<pid>/stat ("pid (comm) S ..."); zombies don't
   count. Done here instead of pgrep/pkill so we know synchronously what was running. */
static int findProcs(const char *name, pid_t *pids, int max) {
    DIR *dir = opendir("/proc");
    int n = 0;
    for (struct dirent *e; dir && n < max && (e = readdir(dir));) {
        if (!isdigit((unsigned char)e->d_name[0]) || !procMatches(e->d_name, name)) continue;
        pids[n++] = (pid_t)atoi(e->d_name);
    }
    if (dir) closedir(dir);
    return n;
}

/* Commands that may precede the real one, with their single-letter options that take a value as the next word (env: `-u NAME`, nice: a bare `-n N`, systemd-run: `-p PROP`;
   `-i`, `-N`, `--adjustment=N`, `--user` etc. take none). A long option with a separate value (`--unit foo`) is not understood: that is what -N is for. */
static const struct { const char *name, *valOpts; } wrappers[] = {
    {"env", "uCS"}, {"nice", "n"}, {"setsid", ""}, {"nohup", ""}, {"prime-run", ""}, {"systemd-run", "HMuEp"},
};

/* Is `base` (of length len) one of the known wrappers? If so, return its value-taking option letters in *valOpts. */
static bool wrapperOpts(const char *base, size_t len, const char **valOpts) {
    for (int i = 0; i < ARRAY_LEN(wrappers); i++) {
        if (len != strlen(wrappers[i].name) || strncmp(base, wrappers[i].name, len)) continue;
        *valOpts = wrappers[i].valOpts;
        return true;
    }
    return false;
}

/* Shells are never a compositor's process name: `-C "sh -c '...'"` says nothing about the real one, and -K would stop every shell of the user's. */
static bool isShell(const char *name) {
    static const char *const shells[] = {"sh", "bash", "dash", "ash", "ksh", "mksh", "zsh", "fish", "csh", "tcsh"};
    for (int i = 0; i < ARRAY_LEN(shells); i++)
        if (!strcmp(name, shells[i])) return true;
    return false;
}

/* The process -K stops (and the already-running check looks for) is the one -N names or the one the -C command starts: its first word after
   leading VAR=value words, wrappers and exec, without its directory and capped to COMM_LEN like a /proc comm name. With neither, picom.
   A shell is refused (see isShell): the name becomes empty, switching -K and the check off. */
/* The word at or after p (blanks skipped); its length goes to *n. */
static const char *nextWord(const char *p, size_t *n) { p += strspn(p, " \t"); *n = strcspn(p, " \t"); return p; }

static void initCompName(void) {
    size_t n = 0;
    const char *p = compositor && !compProc ? nextWord(compositor, &n) : NULL;
    if (compProc) { /* -N may be a path, too: the process name is its last part */
        const char *slash = strrchr(compProc, '/');
        snprintf(compName, sizeof compName, "%.*s", COMM_LEN, slash ? slash + 1 : compProc);
    }
    while (p && n) {
        const char *slash = memrchr(p, '/', n), *base = slash ? slash + 1 : p, *vals = NULL; /* /usr/bin/env is env */
        size_t bn = (size_t)(p + n - base);
        bool envAssign = p[strcspn(p, "= \t")] == '=';
        bool execWord = bn == 4 && !strncmp(base, "exec", 4);
        bool wrapper = wrapperOpts(base, bn, &vals);
        if (!envAssign && !execWord && !wrapper) { /* the command itself */
            snprintf(compName, sizeof compName, "%.*s", (int)MIN(COMM_LEN, bn), base);
            break;
        }
        p = nextWord(p + n, &n);
        while (wrapper && n && *p == '-') { /* skip the wrapper's options (and a value when it takes one) */
            bool takesArg = n == 2 && strchr(vals, p[1]);
            p = nextWord(p + n, &n);
            if (takesArg) p = nextWord(p + n, &n);
        }
    }
    if (isShell(compName)) {
        warn("'%s' is a shell, not the compositor: its process name is unknown, so -K and the already-running check are off (name it with -N, e.g. -N picom)", compName);
        compName[0] = 0;
    }
}

/* stop the compositor while a -K window is fullscreen, start it again afterwards: one that was running, or one that was configured (-C) but absent when the game
   started (e.g. chrysanth launched while a fullscreen game was already up); never if one is running again by then. The wait for the old process to exit is
   asynchronous (see updateCompositor), so a slow compositor does not stall the event loop. */
static void setCompositor(bool stop) {
    static bool told; /* the "nothing to stop" notice is given once, not at every -K window */
    pid_t pids[16];
    nextCompCheck = 0; /* the selection owner is about to change: look again on the next frame */
    if (stop) {
        compStartPending = false; /* a pending restart is cancelled */
        if (compKilled || compAbsent) return;
        if (!compName[0]) { /* unknown: nothing can be stopped, and restarting would spawn a second compositor */
            if (!told) warn("-K window is fullscreen, but the compositor's process name is unknown: nothing to stop (see -N)");
            told = true;
            return;
        }
        int n = findProcs(compName, pids, ARRAY_LEN(pids));
        if (!n) {
            compAbsent = true;
            if (!told) warn("-K window is fullscreen, but no process named '%s' of yours is running: nothing to stop (is that the compositor's name? see -N)", compName);
            told = true;
            return;
        }
        compAbsent = false;
        for (int i = 0; i < n; i++) kill(pids[i], SIGTERM);
        compKilled = true;
        compStopPending = true;
        compStopUntil = monoSec() + (double)(COMP_EXIT_TRIES * COMP_EXIT_POLL_MS) / 1000.0;
        nextCompPoll = 0;
        info("-K window is fullscreen, stopping %s", compName);
    } else {
        bool wasAbsent = compAbsent;
        compAbsent = false;
        if (!(compKilled || (wasAbsent && compositor && compName[0]))) return;
        compStartPending = true; /* start it once any pending SIGTERM has taken effect */
        nextCompPoll = 0;
    }
}

/* The command used to (re)start the compositor: -C, else -N, else picom. */
static const char *compositorCmd(void) { return compositor ? compositor : compProc ? compProc : "picom"; }

static void startCompositorProcess(void) {
    const char *cmd = compositorCmd();
    spawn(cmd);
    info("restarting %s: %s", compName, cmd);
}

/* Complete a pending compositor stop/restart without blocking the render loop; polled every COMP_EXIT_POLL_MS. */
static void updateCompositor(double now) {
    if (!compStopPending && !compStartPending) return;
    if (now < nextCompPoll) return;
    nextCompPoll = now + (double)COMP_EXIT_POLL_MS / 1000.0;
    pid_t pids[1];
    bool running = compName[0] && findProcs(compName, pids, 1);
    if (compStopPending) {
        if (running) {
            if (now < compStopUntil) return;
            compStopPending = false;
            warn("%s did not exit after SIGTERM", compName);
            if (compStartPending) { compStartPending = false; compKilled = false; info("%s is still running, not restarting it", compName); }
            return; /* compKilled stays true if a fullscreen -K window is still up */
        }
        compStopPending = false;
        info("%s stopped", compName);
        if (!compStartPending) return; /* compKilled stays true: restart on fullscreen exit */
    }
    if (compStartPending) {
        if (running) { compStartPending = false; compKilled = false; info("%s is running again, not restarting it", compName); return; }
        startCompositorProcess();
        compStartPending = false;
        compKilled = false;
    }
}

/* Clean shutdown: a compositor stop may still be in flight; wait for it, then start the compositor if we owe one. */
static void finishCompositor(void) {
    pid_t pids[1];
    if (compStopPending) {
        for (int i = 0; i < COMP_EXIT_TRIES && compName[0] && findProcs(compName, pids, 1); i++) poll(NULL, 0, COMP_EXIT_POLL_MS);
        compStopPending = false;
        if (compName[0] && findProcs(compName, pids, 1)) { compStartPending = false; compKilled = false; }
    }
    setCompositor(false);
    if (compStartPending) {
        if (!(compName[0] && findProcs(compName, pids, 1))) startCompositorProcess();
        compStartPending = false;
        compKilled = false;
    }
}

/* The -C command starts once the stale root pixmap is gone and the first shader has built (see main): the compositor cannot latch onto a dead pixmap, and a run
   whose shader does not build exits before one is started; publish() later makes the compositor pick up the new wallpaper. One that is already running (a re-exec,
   say) is left alone, when its name is known. */
static void startCompositor(void) {
    pid_t running;
    if (!compositor || fsKill) return; /* a -K window is already up: its stop (updateFullscreen) comes first */
    if (compName[0] && findProcs(compName, &running, 1)) info("%s is already running, not starting it", compName);
    else spawn(compositor);
}

/* ===== Events and waiting ===== */
static void updateFullscreen(void) {
    unsigned long v[MAX_PROP_ITEMS];
    static int lastState; /* one info line per transition, for checking window rules */
    Window win = getProp(root, A[A_ACTIVE], XA_WINDOW, v) == 1 ? v[0] : 0;
    if (win == root) win = 0; /* some WMs name the root when nothing has focus; selecting input on it would clobber our PropertyChangeMask */
    if (win != watched) { /* follow the active window so its state changes wake us up */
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
    XGetWindowAttributes(d, root, &wa);
    if (wa.width == S.w && wa.height == S.h) return;
    surfaceDestroy();
    surfaceCreate(wa.width, wa.height);
    setResolution();
    dirtyFs = true;
}

/* Is the monitor blanked by DPMS? Xlib has no event for it, so it is polled. */
static bool screenBlanked(void) { CARD16 level; BOOL on; return hasDpms && DPMSInfo(d, &level, &on) && on && level != DPMSModeOn; }

/* A blank monitor needs no frames: check once per DPMS_POLL_SEC, and not while a fullscreen window or screensaver already pauses us. */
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

/* Subscribe to what wakes us up (root properties for the active window, XRandR changes, the screensaver, shader file edits) and probe DPMS.
   The screensaver extension reports the server's idle timeout (and a saver client's window), which xss-lock also uses. A locker started by
   hand (i3lock from a key binding) is neither: its override-redirect window is never active, so only DPMS blanking ends rendering behind it. */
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

/* The single place the program sleeps: until an X event, a shader file change, a signal, or (if `until` is non-negative) that monoSec() time. */
enum { RD_X = 1, RD_WATCH = 2, RD_SIG = 4 }; /* which fds waitEvents() found readable */
static int pollMask(const struct pollfd pf[3]) {
    int mask = 0;
    if (pf[0].revents) mask |= RD_X;
    if (pf[1].revents) mask |= RD_WATCH;
    if (pf[2].revents) mask |= RD_SIG;
    return mask;
}

static int waitEvents(double until) {
    struct pollfd pf[3] = {{ConnectionNumber(d), POLLIN, 0}, {ino, POLLIN, 0}, {sfd, POLLIN, 0}}; /* negative fds are ignored */
    struct timespec ts = {0}, zero = {0}, *timeout = NULL; /* NULL: no deadline */
    /* Events may already sit in Xlib's queue (read by a round trip), so the fd won't wake us for them. Check the other fds with a
       zero timeout so a ready watcher or signal is not missed, and report RD_X since an event is pending. */
    if (XPending(d)) {
        ppoll(pf, 3, &zero, NULL);
        return pollMask(pf) | RD_X;
    }
    if (until >= 0) {
        double dt = until - monoSec();
        if (dt <= 0) {
            ppoll(pf, 3, &zero, NULL);
            return pollMask(pf);
        }
        ts = (struct timespec){.tv_sec = (time_t)dt, .tv_nsec = (long)((dt - (time_t)dt) * 1e9)}; timeout = &ts; /* ppoll, not poll: no ms rounding */
    }
    ppoll(pf, 3, timeout, NULL);
    return pollMask(pf);
}

/* ===== GL context setup ===== */
typedef GLXContext (*CreateContextAttribsFn)(Display *, GLXFBConfig, GLXContext, Bool, const int *);

/* A 3.3 core context for `cfg` if the driver offers one, else whatever it gives us; NULL on failure. */
static GLXContext makeContext(GLXFBConfig cfg) {
    GLXContext c = NULL;
    CreateContextAttribsFn make = (CreateContextAttribsFn)glXGetProcAddress((const GLubyte *)"glXCreateContextAttribsARB");
    if (make) {
        int attrs[] = {GLX_CONTEXT_MAJOR_VERSION_ARB, 3, GLX_CONTEXT_MINOR_VERSION_ARB, 3, GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_CORE_PROFILE_BIT_ARB, None};
        int before = xerrors;
        xerrQuiet = true; /* a driver without 3.3 core fails here, and that is fine: we fall back below */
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

/* Picks the pixmap-capable, non-multisampled config of the root's depth with the best score: 4 * single-buffered + 2 * no depth/stencil + (same visual as the root),
   and avoids GLX_SLOW_CONFIG / GLX_NON_CONFORMANT_CONFIG unless nothing else fits. Double-buffered configs are drawn to the front buffer. Fills fbcfg and fbDbl;
   dies if there is none. The server filters the configs and one XGetVisualInfo supplies every visual's depth, avoiding per-config round trips. */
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

/* GL up: config, context, surface, the first shader that builds (a broken file in a shader directory just moves on to the next), vertex array, uniforms */
static void initGL(void) {
    XGetWindowAttributes(d, root, &wa);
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
    unsigned vao; glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    useProgram(np);
}

/* ===== Options and config ===== */
/* Every setting: its letter (0: a section heading, with `help` as the heading), config key (NULL: command line only), argument name and help text.
   The getopt string, config keys and usage text all come from this table; setOption() interprets the letters. */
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
    if (end == s || *end || !isfinite(v)) die("bad number for %s: %s", opt, s); /* "nan"/"inf" parse too but would freeze time or zero the frame period */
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

/* Clean a value in place: trim it, optionally drop a trailing # comment, then optionally strip one pair of matching "" or ''. List values
   keep their quotes, since a comma separator may sit inside one. A quote opens a quoted item only at value/item start, so an apostrophe in
   an unquoted name is just a character; a # inside quotes is part of the value. */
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
                /* an unmatched quote is just a character, so a trailing comment still strips */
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

/* Add every non-empty item of comma-separated `val` (modified in place) to `l`. An item may be quoted with "" or '' to contain commas;
   the quotes are stripped. */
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

/* The only place settings are interpreted, from the config file or command line (`opt` is the option letter). `val` may be modified;
   `what` names the setting in errors. */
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

/* Check ranges once everything is read, so a bad config value can still be overridden on the command line; messages name its source.
   (parseNum already rejects non-numbers and non-finite values.) */
static void checkSettings(void) {
    if (!(scale > 0 && scale <= 1)) die("%s must be in (0, 1], not %g", srcOf('r'), scale);
    if (!(fps >= FPS_MIN && fps <= FPS_MAX)) die("%s must be in [%g, %g], not %g", srcOf('F'), FPS_MIN, FPS_MAX, fps);
    if (!(fabs(speed) <= SPEED_MAX)) die("%s must be in [-%g, %g], not %g", srcOf('s'), SPEED_MAX, SPEED_MAX, speed);
    if (!(wrapSec >= 0)) die("%s must not be negative, not %g", srcOf('T'), wrapSec);
}

/* Config file: `key = value` per line (see chrysanth.conf, README.md). Read before the command line, which overrides single values and
   adds to lists. A NULL path does nothing. */
static void loadConfig(const char *path, bool mustExist) {
    FILE *f = path ? fopen(path, "r") : NULL;
    if (!f && path && mustExist) die("%s: %s", path, strerror(errno));
    if (!f) return;
    if (!getenv("CHRYSANTH_SKIP_CONFIG_LOG")) info("config: %s", path);
    const char *base = strrchr(path, '/'); /* quote the file's own name: the start of a long path says nothing */
    base = base ? base + 1 : path;
    char *line = NULL; size_t cap = 0;
    for (int ln = 1; getline(&line, &cap, f) > 0; ln++) {
        char *s = trim(line), *eq = strchr(s, '=');
        if (!*s || *s == '#' || *s == ';') continue;
        if (!eq) { warn("%s:%d: expected key = value", path, ln); continue; }
        *eq = 0;
        char *key = trim(s), what[64];
        int opt = optionForConfigKey(key);
        if (!opt) { warn("%s:%d: unknown key '%s'", path, ln, key); continue; }
        char *val = clean(eq + 1, true, !isListOption(opt)); /* a list keeps its quotes: a comma may be inside them */
        if (!*val) { warn("%s:%d: empty value for '%s'", path, ln, key); continue; }
        snprintf(what, sizeof what, "%.40s in %.15s", key, base);
        if (opt == 'f' && val[0] != '/' && val[0] != '~') { /* a relative shader path is relative to the config file: a checkout works from any cwd */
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
    free(line);
    fclose(f);
}

static ssize_t exePath(char *buf, size_t size) { /* this binary's path, NUL-terminated in buf; <= 0 on failure */
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n > 0) buf[n] = 0;
    return n;
}

/* Return `p` if it names a readable file, else free it and return NULL. */
static char *readablePath(char *p) {
    if (p && access(p, R_OK)) { free(p); return NULL; }
    return p;
}

/* Default config: $XDG_CONFIG_HOME/chrysanth/chrysanth.conf (else ~/.config/chrysanth/chrysanth.conf), then
   chrysanth.conf next to the running binary (so a checkout works as it is); NULL if neither exists. */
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

/* ===== Shader selection and wrapper ===== */
/* The shader setting may name a directory: its .frag files (not hidden, regular after symlinks) are the candidates, a random one first;
   initGL() uses the first that compiles. */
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

/* Re-execute ourselves as `env <wrapper> <this binary> <same args>` so things like DRI_PRIME=1 (or prime-run, nice -n 10, ...) take
   effect before any GL/X work happens. CHRYSANTH_WRAPPED marks the second run, which skips this (it reads the same config and would
   otherwise loop). */
static void applyWrapper(int argc, char **argv) {
    if (getenv("CHRYSANTH_WRAPPED")) { /* second run: the config was already read and announced by the first */
        unsetenv("CHRYSANTH_WRAPPED");
        unsetenv("CHRYSANTH_SKIP_CONFIG_LOG");
        return;
    }
    if (!wrapCmd) return;
    char exe[EXE_PATH_MAX], *script = NULL;
    if (exePath(exe, sizeof exe) <= 0 || asprintf(&script, "exec env %s \"$@\"", wrapCmd) < 0) die("cannot apply wrapper");
    info("wrapper: env %s", wrapCmd);
    setenv("CHRYSANTH_WRAPPED", "1", 1);
    setenv("CHRYSANTH_SKIP_CONFIG_LOG", "1", 1); /* the second run re-reads the same config: don't announce it twice */
    /* sh -c script sh exe args...: "$@" is exe plus the original arguments */
    char *nv[argc + 6];
    int n = 0;
    nv[n++] = "sh"; nv[n++] = "-c"; nv[n++] = script; nv[n++] = "sh"; nv[n++] = exe;
    for (int i = 1; i < argc; i++) nv[n++] = argv[i];
    nv[n] = NULL;
    execv("/bin/sh", nv);
    die("/bin/sh: %s", strerror(errno));
}

/* ===== Command line and main ===== */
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

/* Reads the config file, then the command line on top of it. Exits for -h, for a bad option and for a missing shader. */
static void readSettings(int argc, char **argv) {
    char optString[2 * ARRAY_LEN(options) + 1] = "", *o = optString; /* the getopt string: each letter, then ':' if it takes an argument */
    for (int i = 0; i < ARRAY_LEN(options); i++)
        if (options[i].opt) o += sprintf(o, "%c%s", options[i].opt, *options[i].arg ? ":" : "");

    /* The config file is read first so the command line can override it; find -c before the real option pass. Act on -h and -q here too:
       the "config:" notice must obey -q, and a broken config file must not get in the way of the help. */
    const char *cfgPath = NULL;
    opterr = 0;
    for (int c; (c = getopt_long(argc, argv, optString, longOpts, NULL)) != -1;) {
        if (c == 'c') cfgPath = optarg;
        else if (c == 'q') quiet = true;
        else if (c == 'h') { usage(stdout, true); exit(0); }
    }
    opterr = 1;
    optind = 0; /* 0, not 1: makes glibc and musl start over, including their argv reordering state */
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

/* Entry point. */
int main(int argc, char **argv) {
    readSettings(argc, argv);
    applyWrapper(argc, argv);
    initCompName(); /* after the wrapper's re-exec, so that its notice is printed once */
    info("window rules: %d pause exceptions, %d kill compositor, %d borderless kill", pauseExempt.n, killComp.n, killCompBorderless.n);
    resolveShader();
    checkSettings();

    setupSignals();
    openDisplay();
    /* takeOverRoot() first, before this connection creates any X resource (see there). A shader that does not compile exits in initGL(), after the previous wallpaper
       is gone, as it did originally. The compositor starts once GL is up and the first shader has built, a little later than it used to: nothing gets started for a run
       that exits right away, and the first publish() makes it pick up the new wallpaper. */
    takeOverRoot();
    initGL();
    initEvents();
    updateFullscreen(); /* before startCompositor: a -K window already up must stop it, not have it started first */
    startCompositor();

    /* running shader time is accumulated frame by frame, so a pause simply adds nothing */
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
        bool compPending = compStopPending || compStartPending;
        /* Paused: block until an X event, a file change or a signal; blanking also wakes for the next DPMS check, and a pending compositor
           operation for its next poll. The first frame after a pause is due at once. */
        if (fsPaused || saverOn || blanked) {
            lastNow = -1; nextT = 0;
            double wake = -1;
            if (compPending) wake = nextCompPoll;
            else if (!fsPaused && !saverOn) wake = nextDpmsT;
            ready = waitEvents(wake);
            continue;
        }
        /* A static shader has nothing left to do: sleep until something changes the surface or the program. */
        if (dynKind == DYN_NONE && S.announced && !needRender) {
            lastNow = -1; nextT = 0;
            double wake = -1;
            if (compPending) wake = nextCompPoll;
            else if (!hasXfixes) wake = nextCompCheck;
            ready = waitEvents(wake);
            continue;
        }
        /* Not due yet: sleep, but wake for events, reloads and checks. */
        if (now < nextT) {
            double wake = nextT;
            if (compPending && nextCompPoll < wake) wake = nextCompPoll;
            if (!hasXfixes && nextCompCheck < wake) wake = nextCompCheck;
            ready = waitEvents(wake);
            continue;
        }

        double period = 1.0 / fps, real = lastNow < 0 ? period : now - lastNow;
        double dt = fmin(real, fmax(STALL_MIN_SEC, STALL_PERIODS * period)); /* after a stall the animation goes on, it doesn't jump */
        if (lastNow >= 0) shaderT += dt * speed; /* the first frame, and the first after a pause, must not advance time */
        if (wrapSec > 0 && fabs(shaderT) >= wrapSec) shaderT = fmod(shaderT, wrapSec); /* -T: keeps the float uniform fine-grained on a wallpaper that runs for weeks */
        lastNow = now;
        double r0 = monoSec();
        renderFrame(shaderT, dt, frameNo++);
        publish();
        needRender = false;
        double after = monoSec();
        adaptScale(after - r0, period, after);
        /* iDate only changes once a second; everything else follows fps */
        if (dynKind == DYN_DATE) period = fmax(period, 1.0);
        /* absolute deadlines keep the rate steady; more than a frame behind (or the first frame after a pause): resync to one frame from now, no catch-up burst */
        nextT += period;
        if (after - nextT > period) nextT = after + period;
        ready = RD_WATCH | RD_SIG; /* also check signals and reloads during overload */
    }

    /* clean shutdown: the live pixmap dies with us, so leave a still of the last frame as the wallpaper */
    leaveStill();
    finishCompositor(); /* after leaveStill, so a restarted picom finds the wallpaper; exiting while a -K window is fullscreen must not leave the desktop without picom */
    surfaceDestroy();
    glXDestroyContext(d, ctx);
    XCloseDisplay(d);
    return 0;
}
