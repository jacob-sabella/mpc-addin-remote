// The Open MPC Plugin Manager 3 (open-mpc/plugin-manager, MIT) shows its page over MPC's screen and takes the data
// wheel, its press and the buttons that change MPC's screen out of what MPC reads (its shim/src/dispswap.c), for as
// long as <dir>/open is fresh. Presses queued here only pass through that filter when its library is ahead of this one in
// LD_PRELOAD, and the order is the order of installing. So while its page is up they go to it straight away, as its
// own shim sends the hardware's: "wheel N" and "press" to <dir>/input.sock, and <dir>/open removed for MENU and the like.
#ifndef MANAGER_PAGE_H
#define MANAGER_PAGE_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MANAGER_FRESH_S 3

// From its src/pmbuttons.h (made from the button maps of Akai's MPC SDK): per model the notes on channel 1 of the
// wheel's press, and of the buttons that go to another screen of MPC. 0 ends a list.
static const struct manager_model { const char *model; uint8_t press[2], leave[32]; } manager_models[] = {
    { "force", { 111 }, { 1, 2, 3, 4, 9, 11, 35, 36, 37, 116, 117 } },
    { "mpc-key-37-gen-2", { 58, 111 }, { 2, 3, 5, 41, 50, 52, 115, 116, 118, 119, 120, 121, 123, 125, 126, 127 } },
    { "mpc-key-37", { 58, 111 }, { 2, 3, 5, 6, 41, 42, 50, 52, 115, 116, 121, 123, 125, 126, 127 } },
    { "mpc-key-61", { 58, 111 }, { 2, 3, 5, 6, 41, 52, 115, 116, 121, 123, 125, 126, 127 } },
    { "mpc-live-ii", { 58, 111 }, { 2, 3, 5, 6, 8, 41, 42, 43, 50, 52, 115, 116, 123, 126, 127 } },
    { "mpc-live-iii", { 58, 111 }, { 2, 3, 5, 6, 8, 12, 33, 41, 42, 43, 44, 50, 52, 112, 114, 115, 116, 121, 123, 125, 126, 127 } },
    { "mpc-live", { 58, 111 }, { 2, 3, 5, 6, 8, 41, 42, 43, 50, 52, 115, 116, 123, 125, 126, 127 } },
    { "mpc-one-gen-2", { 58, 111 }, { 2, 3, 5, 6, 8, 12, 41, 42, 43, 50, 52, 115, 116, 126, 127 } },
    { "mpc-one", { 58, 111 }, { 2, 3, 5, 6, 8, 41, 42, 43, 50, 52, 115, 116, 123, 125, 126, 127 } },
    { "mpc-x", { 58 }, { 2, 3, 5, 6, 8, 41, 42, 43, 50, 52, 115, 116, 123, 125, 126, 127 } },
    { "mpc-xl", { 111 }, { 12, 13, 31, 32, 33, 41, 42, 43, 50, 52, 58, 60, 112, 114, 123, 125, 126, 127 } },
};

// The entry for a /proc/device-tree/model text ("Akai Professional MPC Live III"); MENU and MAIN for one not listed.
static const struct manager_model *manager_model_of(const char *dt)
{
    static const struct manager_model other = { "", { 58, 111 }, { 52, 123 } };
    static const char *const alias[][2] = { { "mpc-touch", "mpc-live" }, { "mpc-one+", "mpc-one" }, { "mpc-x-se", "mpc-x" } };
    char m[48];
    size_t k = 0;
    if (!strncmp(dt, "Akai Professional ", 18)) dt += 18;
    for (; *dt && *dt != '\n' && k + 1 < sizeof m; dt++)
        m[k++] = *dt == ' ' ? '-' : *dt >= 'A' && *dt <= 'Z' ? (char)(*dt + 32) : *dt;
    m[k] = 0;
    if (strstr(m, "force")) strcpy(m, "force");
    for (size_t i = 0; i < sizeof alias / sizeof *alias; i++) if (!strcmp(m, alias[i][0])) strcpy(m, alias[i][1]);
    for (size_t i = 0; i < sizeof manager_models / sizeof *manager_models; i++)
        if (!strcmp(m, manager_models[i].model)) return &manager_models[i];
    return &other;
}

static int manager_has(const uint8_t *l, int n, uint8_t note)
{
    for (int i = 0; i < n && l[i]; i++) if (l[i] == note) return 1;
    return 0;
}

static int manager_say(const char *dir, const char *msg)   // 0 when its page got it
{
    struct sockaddr_un to = { .sun_family = AF_UNIX };
    if (snprintf(to.sun_path, sizeof to.sun_path, "%s/input.sock", dir) >= (int)sizeof to.sun_path) return -1;
    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    ssize_t r = sendto(s, msg, strlen(msg), MSG_DONTWAIT, (struct sockaddr *)&to, sizeof to);
    close(s);
    return r < 0 ? -1 : 0;
}

// Call with the queue's lock held. 1: the Manager's page took this message, MPC must not get it.
static int manager_takes(const uint8_t m[3])
{
    static const struct manager_model *md;
    static uint8_t held;                           // a wheel press it took: its release is taken too, page or not
    int note = m[0] == 0x90 || m[0] == 0x80, down = m[0] == 0x90 && m[2];
    if (!note && !(m[0] == 0xB0 && m[1] == 100)) return 0;
    if (note && !down) { if (!held || held != m[1]) return 0; held = 0; return 1; }

    const char *e = getenv("OMM_PAGE_DIR"), *dir = e && *e ? e : "/run/openmpc-page";   // as its shim finds it
    char gate[200], msg[16];
    struct stat st;
    snprintf(gate, sizeof gate, "%s/open", dir);
    if (stat(gate, &st) || time(NULL) - st.st_mtime > MANAGER_FRESH_S) return 0;
    if (!note) {
        snprintf(msg, sizeof msg, "wheel %d", m[2] < 64 ? m[2] : m[2] - 128);
        return !manager_say(dir, msg);
    }
    if (!md) {
        char b[96] = "";
        FILE *f = fopen("/proc/device-tree/model", "r");
        if (f) { if (!fgets(b, sizeof b, f)) b[0] = 0; fclose(f); }
        md = manager_model_of(b);
    }
    if (manager_has(md->press, 2, m[1])) {
        if (manager_say(dir, "press")) return 0;
        held = m[1];
        return 1;
    }
    if (manager_has(md->leave, 32, m[1])) unlink(gate);   // MPC gets the button, its page leaves the screen
    return 0;
}

#endif
