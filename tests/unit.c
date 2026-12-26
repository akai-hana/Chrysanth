/* Unit tests for the pure helpers in chrysanth.c. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <string.h>

#define main chrysanth_main
#include "../chrysanth.c"
#undef main

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

static void displayCase(const char *a, const char *b, bool same) {
    DisplayId x, y;
    bool ok = parseDisplay(a, &x) && parseDisplay(b, &y);
    CHECK(ok && sameDisplayId(&x, &y) == same);
}

static void compNameCase(const char *cmd, const char *expect) {
    char out[64] = "unchanged";
    bool ok = deriveCompName(cmd, out, sizeof out);
    bool good = (expect != NULL) == ok && (!expect || !strcmp(out, expect));
    if (!good) fprintf(stderr, "FAIL compName(%s): ok=%d out=%s expected=%s\n", cmd, ok, out, expect ? expect : "(none)");
    CHECK(good);
}

int main(void) {
    displayCase(":0", ":0.0", true);
    displayCase(":0", ":0", true);
    displayCase(":0", ":1", false); /* display number matters */
    displayCase(":0.0", ":0.1", false);
    displayCase(":12", ":12.0", true);
    displayCase(":0", "unix/:0", true);
    displayCase(":0", "UNIX/:0.0", true);
    displayCase(":0.1", "unix/:0.1", true);
    displayCase("unix/:2.3", ":2.3", true);
    displayCase(":2.3", "unix/:2.0", false);
    displayCase("Host:10.2", "host:10.2", true);
    displayCase("host:10.2", "host:10.3", false);
    displayCase(":0", "localhost:0", false);
    DisplayId id;
    CHECK(!parseDisplay("", &id));
    CHECK(!parseDisplay(":",&id));
    CHECK(!parseDisplay(":.0", &id));
    CHECK(!parseDisplay(":0.", &id));
    CHECK(!parseDisplay(":1.2.3", &id));
    CHECK(!parseDisplay(":-1", &id));
    CHECK(!parseDisplay(":9999999999", &id));

    struct timespec ts = waitTimeout(0.25);
    CHECK(ts.tv_sec == 0 && ts.tv_nsec == 250000000L);
    ts = waitTimeout(1.5);
    CHECK(ts.tv_sec == 1 && ts.tv_nsec == 500000000L);
    ts = waitTimeout(12345.999999999999);
    CHECK(ts.tv_sec >= 12345 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L);
    ts = waitTimeout(nextafter(1.0, 0.0));
    CHECK(ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L);
    ts = waitTimeout(nextafter(1.0, 2.0));
    CHECK(ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000L);
    ts = waitTimeout(1e30);
    CHECK(ts.tv_sec == 1000000000 && ts.tv_nsec == 0);
    ts = waitTimeout(0);
    CHECK(ts.tv_sec == 0 && ts.tv_nsec == 0);
    ts = waitTimeout(-1);
    CHECK(ts.tv_sec == 0 && ts.tv_nsec == 0);

    compNameCase("picom", "picom");
    compNameCase("  /usr/bin/picom --config x", "picom");
    compNameCase("DRI_PRIME=1 picom", "picom");
    compNameCase("FOO=bar env -u X DRI_PRIME=1 'picom' --foo", "picom");
    compNameCase("env -i -- /usr/local/bin/picom", "picom");
    compNameCase("env -C '/tmp/dir' FOO='bar baz' picom", "picom");
    compNameCase("env --chdir=/tmp --unset FOO picom", "picom");
    compNameCase("env --ignore-environment picom", "picom");
    compNameCase("env --block-signal picom", "picom");
    compNameCase("env --block-signal=TERM picom", "picom");
    compNameCase("env -" " picom", "picom");
    compNameCase("env -u 'X Y' picom", "picom");
    compNameCase("env --unset FOO picom", "picom");
    compNameCase("env --chdir /tmp picom", "picom");
    compNameCase("env -- picom", "picom");
    compNameCase("nice -n 10 picom", "picom");
    compNameCase("nice -10 picom", "picom");
    compNameCase("nice --adjustment=10 picom", "picom");
    compNameCase("setsid -f picom", "picom");
    compNameCase("setsid --fork picom", "picom");
    compNameCase("nohup picom", "picom");
    compNameCase("prime-run picom --flag", "picom");
    compNameCase("exec -a foo picom", "picom");
    compNameCase("exec env -i picom", "picom");
    compNameCase("systemd-run --user --unit=foo --property=Type=simple picom", "picom");
    compNameCase("systemd-run -p Type=simple picom", "picom");
    compNameCase("time -f %e picom", "picom");
    compNameCase("time --output=/tmp/t picom", "picom");
    compNameCase("command picom", "picom");
    compNameCase("command -p picom", "picom");
    compNameCase("command -v picom", NULL);
    compNameCase("if picom", NULL);
    compNameCase("eval picom", NULL);
    compNameCase("env FOO='*' picom", "picom");
    compNameCase("/tmp/*/picom", NULL);
    compNameCase("~/bin/picom", NULL);
    compNameCase("abcdefghijklmnop", "abcdefghijklmno"); /* COMM_LEN */
    compNameCase("sh -c 'picom'", "sh");
    compNameCase("picom # trailing comment", "picom");
    compNameCase("", NULL);
    compNameCase("   ", NULL);
    compNameCase("FOO=bar", NULL);
    compNameCase("env -i", NULL);
    compNameCase("env -Z picom", NULL);
    compNameCase("env -u", NULL);
    compNameCase("env --=x picom", NULL);
    compNameCase("nice - picom", NULL);
    compNameCase("nice --bogus picom", NULL);
    compNameCase("systemd-run --unknown=x picom", NULL);
    compNameCase("env -S 'picom -b'", NULL);
    compNameCase("env --split-string='picom -b'", NULL);
    compNameCase("echo hi; picom", NULL);
    compNameCase("picom | cat", NULL);
    compNameCase("FOO=$(which picom) picom", NULL);
    compNameCase("env FOO=$HOME picom", NULL);
    compNameCase("env FOO=~ picom", NULL);
    compNameCase("env 'unterminated picom", NULL);
    compNameCase("picom ~", NULL);
    compNameCase("picom --opt=~", NULL);
    compNameCase("picom {a,b}", NULL);
    compNameCase("! picom", NULL);
    compNameCase("env --unit", NULL);

    CHECK(isShell("sh") && isShell("bash") && isShell("fish"));
    CHECK(!isShell("picom") && !isShell("shx"));

    compState = COMP_IDLE;
    CHECK(!compositorPending());
    compState = COMP_ABSENT;
    CHECK(!compositorPending());
    compState = COMP_STOPPED;
    CHECK(!compositorPending());
    compState = COMP_STOPPING;
    CHECK(compositorPending());
    compState = COMP_STOPPING_RESTART;
    CHECK(compositorPending());
    compState = COMP_RESTART;
    CHECK(compositorPending());
    compState = COMP_RESTART_FROM_ABSENT;
    CHECK(compositorPending());
    compState = COMP_IDLE;

    if (failures) { fprintf(stderr, "%d unit check(s) failed\n", failures); return 1; }
    puts("unit tests passed");
    return 0;
}
