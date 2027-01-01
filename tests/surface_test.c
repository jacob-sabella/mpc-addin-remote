// src/surface.c against tests/fake_asound.c: presses queued for MPC come out of its reads between the hardware's
// messages (never inside a sysex or a message), the hardware's running status survives them, poll() wakes for them,
// and other ports and a disabled addin are left alone.
#include "../src/surface.h"
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct _snd_rawmidi snd_rawmidi_t;
int snd_rawmidi_open(snd_rawmidi_t **, snd_rawmidi_t **, const char *, int);
ssize_t snd_rawmidi_read(snd_rawmidi_t *, void *, size_t);
int snd_rawmidi_close(snd_rawmidi_t *);
ssize_t snd_rawmidi_write(snd_rawmidi_t *, const void *, size_t);
int snd_rawmidi_poll_descriptors(snd_rawmidi_t *, struct pollfd *, unsigned int);
void fake_hw_write(const void *, size_t);

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

// What MPC would do: wait in poll(), then read. Returns the bytes read (0: poll timed out).
static int mpc_read(snd_rawmidi_t *h, unsigned char *b, size_t n, int timeout)
{
    struct pollfd p[2] = { { .fd = 0, .events = 0 } };
    snd_rawmidi_poll_descriptors(h, &p[1], 1);
    if (poll(p, 2, timeout) <= 0 || !(p[1].revents & POLLIN)) return 0;
    return (int)snd_rawmidi_read(h, b, n);
}

int main(void)
{
    struct surface_track t = { 0 };
    const unsigned char sx[] = { 0xF0, 1, 2 }, sx_end[] = { 3, 0xF7 };
    surface_track_feed(&t, sx, 3); CHECK(!surface_track_boundary(&t));
    surface_track_feed(&t, sx_end, 2); CHECK(surface_track_boundary(&t));
    const unsigned char half[] = { 0x99, 36 }, rest[] = { 100 }, run[] = { 37, 90 }, prog[] = { 0xC0 };
    surface_track_feed(&t, half, 2); CHECK(!surface_track_boundary(&t) && t.status == 0x99);
    surface_track_feed(&t, rest, 1); CHECK(surface_track_boundary(&t));
    surface_track_feed(&t, run, 1); CHECK(!surface_track_boundary(&t));
    surface_track_feed(&t, run + 1, 1); CHECK(surface_track_boundary(&t) && t.status == 0x99);
    const unsigned char clk[] = { 0x99, 0xF8, 38 };
    surface_track_feed(&t, clk, 3); CHECK(!surface_track_boundary(&t));   // a clock byte inside a message changes nothing
    surface_track_feed(&t, prog, 1); CHECK(!surface_track_boundary(&t) && t.need == 1);

    const unsigned char play[3] = { 0x90, 82, 127 };
    unsigned char b[64];
    snd_rawmidi_t *in, *pub;

    // off: nothing is hooked
    CHECK(snd_rawmidi_open(&in, NULL, "hw:1,0,1", 0) == 0 && !surface_active() && surface_send(play) == -1);
    snd_rawmidi_close(in);

    surface_enable(1);
    CHECK(snd_rawmidi_open(&pub, NULL, "hw:1,0,0", 0) == 0 && !surface_active());   // the Public port isn't the buttons
    CHECK(snd_rawmidi_open(&in, NULL, "hw:1,0,1", 0) == 0 && surface_active() && strstr(surface_status(), "Private"));

    // a press while MPC waits in poll(): it wakes and reads the press
    CHECK(surface_send(play) == 0);
    CHECK(mpc_read(in, b, sizeof b, 1000) == 3 && !memcmp(b, play, 3));
    CHECK(mpc_read(in, b, sizeof b, 50) == 0);                                    // nothing else is there

    // the hardware is half way through a sysex: the press waits for its end
    const unsigned char hb1[] = { 0xF0, 0x47, 0x7F }, hb2[] = { 0x40, 0x01, 0xF7 };
    fake_hw_write(hb1, 3);
    CHECK(mpc_read(in, b, sizeof b, 1000) == 3 && !memcmp(b, hb1, 3));
    CHECK(surface_send(play) == 0);
    fake_hw_write(hb2, 3);
    CHECK(mpc_read(in, b, sizeof b, 1000) == 3 && !memcmp(b, hb2, 3));
    CHECK(mpc_read(in, b, sizeof b, 1000) == 3 && !memcmp(b, play, 3));

    // a pad (ch 10) then a press, then the pad's release in running status: its status byte is put back
    const unsigned char pad[] = { 0x99, 36, 100 }, pad_off_run[] = { 36, 0 };
    unsigned long tp = surface_tap_pos();
    fake_hw_write(pad, 3);
    CHECK(mpc_read(in, b, sizeof b, 1000) == 3);
    CHECK(surface_send(play) == 0);
    fake_hw_write(pad_off_run, 2);
    CHECK(mpc_read(in, b, sizeof b, 1000) == 3 && !memcmp(b, play, 3));
    CHECK(mpc_read(in, b, sizeof b, 1000) == 3 && b[0] == 0x99 && b[1] == 36 && b[2] == 0);
    {   // the tap saw the hardware's two messages (the release's status restored from running status), not the press
        uint8_t m[3];
        CHECK(surface_tap_next(&tp, m) == 1 && m[0] == 0x99 && m[1] == 36 && m[2] == 100);
        CHECK(surface_tap_next(&tp, m) == 1 && m[0] == 0x99 && m[1] == 36 && m[2] == 0);
        CHECK(surface_tap_next(&tp, m) == 0);
    }

    // MPC reading one byte at a time gets the whole press, in order
    CHECK(surface_send(play) == 0);
    for (int i = 0; i < 3; i++) CHECK(mpc_read(in, b, 1, 1000) == 1 && b[0] == play[i]);

    // a full queue says so
    int sent = 0;
    while (surface_send(play) == 0 && sent < 1000) sent++;
    CHECK(sent == 64);
    int got = 0, r;
    while ((r = mpc_read(in, b, sizeof b, 50)) > 0) got += r;
    CHECK(got == 64 * 3);

    // closed: not hooked any more
    snd_rawmidi_close(in);
    CHECK(!surface_active() && surface_send(play) == -1);
    snd_rawmidi_close(pub);

    printf(fails ? "surface: %d FAILED\n" : "surface: all passed\n", fails);
    // lights MPC writes: button LED controllers and pad / step colour sysex (two ids in one message, split writes)
    {
        snd_rawmidi_t *lh = (snd_rawmidi_t *)&fails;   // any handle: the write hook only keys its parser on it
        const unsigned char cc[] = { 0xB0, 49, 3, 86, 1 };                     // SHIFT bright, then running status
        const unsigned char px1[] = { 0xF0, 0x47, 0x7F, 0x58, 0x65, 0x00, 0x08, 4, 127, 0 };
        const unsigned char px2[] = { 0, 64, 0, 10, 20, 0xF7 };
        CHECK(snd_rawmidi_write(lh, cc, sizeof cc) == (ssize_t)sizeof cc);
        CHECK(snd_rawmidi_write(lh, px1, sizeof px1) == (ssize_t)sizeof px1);
        CHECK(snd_rawmidi_write(lh, px2, sizeof px2) == (ssize_t)sizeof px2);
        char js[4096];
        CHECK(surface_leds_json(js, sizeof js) > 0);
        CHECK(strstr(js, "\"1:49\":3") && strstr(js, "\"1:86\":1"));
        CHECK(strstr(js, "\"model\":88") && strstr(js, "\"4\":[127,0,0]") && strstr(js, "\"64\":[0,10,20]"));
        CHECK(surface_leds_json(js, 8) == -1);
    }
    // a Force Q-Link display write: region page 1, columns 2-4 = 0x81 0x7E 0xFF (encoded as floled.c does)
    {
        snd_rawmidi_t *lh = (snd_rawmidi_t *)&fails;
        const unsigned char cols[3] = { 0x81, 0x7E, 0xFF };
        unsigned char m[40] = { 0xF0, 0x47, 0x7F, 0x40, 0x0B, 0, 0, 3, 1, 1, 2, 4 };
        int nb = 3, packed = (nb * 8 + 6) / 7;
        m[6] = (unsigned char)(5 + packed);
        for (int bit = 0; bit < nb * 8; bit++)
            if ((cols[bit >> 3] >> (7 - (bit & 7))) & 1) m[12 + bit / 7] |= (unsigned char)(1 << (6 - bit % 7));
        m[12 + packed] = 0xF7;
        CHECK(snd_rawmidi_write(lh, m, (size_t)(13 + packed)) == 13 + packed);
        static char oj[16384];
        CHECK(surface_oleds_json(oj, sizeof oj) > 0);
        // each display = a separator, a quote, 1024 hex digits, a quote; page 1 column 2 is byte 130 -> hex 260
        const char *pg = strstr(oj, "\"pages\":[");
        CHECK(pg && !strncmp(pg + 9 + 3 * 1027 + 2 + 260, "817eff", 6));
        CHECK(surface_oleds_json(oj, 100) == -1);
    }
    // the Plugin Manager's page is up (its <dir>/open is fresh): the wheel and its press go to its socket, a button that
    // changes MPC's screen takes the page down and reaches MPC, everything else reaches MPC as before
    {
        char dir[] = "/tmp/surface_pm_XXXXXX", gate[64], got[32];
        CHECK(mkdtemp(dir) && !setenv("OMM_PAGE_DIR", dir, 1));
        snprintf(gate, sizeof gate, "%s/open", dir);
        struct sockaddr_un a = { .sun_family = AF_UNIX };
        snprintf(a.sun_path, sizeof a.sun_path, "%s/input.sock", dir);
        int s = socket(AF_UNIX, SOCK_DGRAM, 0);
        CHECK(!bind(s, (struct sockaddr *)&a, sizeof a));
        snd_rawmidi_t *pi;
        CHECK(snd_rawmidi_open(&pi, NULL, "hw:1,0,1", 0) == 0 && surface_active());
        const unsigned char back2[3] = { 0xB0, 100, 126 }, wp[3] = { 0x90, 111, 127 }, wr[3] = { 0x90, 111, 0 };
        const unsigned char menu[3] = { 0x90, 123, 127 };
        ssize_t n;
        CHECK(surface_send(back2) == 0 && mpc_read(pi, b, sizeof b, 1000) == 3 && !memcmp(b, back2, 3));   // no page: as before
        FILE *f = fopen(gate, "w"); CHECK(f != NULL); if (f) fclose(f);
        CHECK(surface_send(back2) == 0 && (n = recv(s, got, sizeof got, MSG_DONTWAIT)) == 8 && !memcmp(got, "wheel -2", 8));
        CHECK(surface_send(wp) == 0 && (n = recv(s, got, sizeof got, MSG_DONTWAIT)) == 5 && !memcmp(got, "press", 5));
        CHECK(surface_send(wr) == 0 && recv(s, got, sizeof got, MSG_DONTWAIT) < 0);
        CHECK(mpc_read(pi, b, sizeof b, 50) == 0);                                  // MPC saw none of it
        CHECK(surface_send(play) == 0 && mpc_read(pi, b, sizeof b, 1000) == 3 && !memcmp(b, play, 3) && !access(gate, F_OK));
        CHECK(surface_send(menu) == 0 && mpc_read(pi, b, sizeof b, 1000) == 3 && !memcmp(b, menu, 3) && access(gate, F_OK));
        f = fopen(gate, "w"); if (f) fclose(f);
        close(s); unlink(a.sun_path);                                               // nobody listens: MPC gets the wheel
        CHECK(surface_send(back2) == 0 && mpc_read(pi, b, sizeof b, 1000) == 3 && !memcmp(b, back2, 3));
        snd_rawmidi_close(pi);
        unlink(gate); rmdir(dir);
        unsetenv("OMM_PAGE_DIR");
    }
    return fails != 0;
}
