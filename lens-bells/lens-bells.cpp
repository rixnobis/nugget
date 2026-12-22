/*
 * Carol of the Bells on the CD-ROM drive's lens.
 *
 * Test (19h) subfunctions 13h/14h push the lens outwards/inwards with the
 * tracking coil, 11h/12h push it up/down with the focus coil. Alternating a
 * pair makes the lens vibrate; one pair is one cycle. The sled does not move
 * and the spindle is never started.
 *
 * Safety rules, enforced here and not by the caller:
 *  - refuse to play while the drive motor is running
 *  - never write a command before the previous one was acknowledged
 *  - any error response, or no response for 100 ms, ends the run
 *  - a test tone lasts 3 s, the tune about half a minute, and a run is
 *    followed by a pause before the next one can start
 *  - both coils are switched off between notes and at the end of a run:
 *    CX(20) is tracking off and sled off, CX(00) is focus off
 *
 * Melody: Mykola Leontovych, "Shchedryk" (1916), soprano line.
 */

#include <stdint.h>

#include "common/hardware/cdrom.h"
#include "common/hardware/hwregs.h"
#include "common/syscalls/syscalls.h"
#include "psyqo/application.hh"
#include "psyqo/font.hh"
#include "psyqo/gpu.hh"
#include "psyqo/scene.hh"
#include "psyqo/simplepad.hh"

namespace {

// ---------------------------------------------------------------- time base
// Root counter 2 on sysclk/8, extended to 32 bits by polling. It wraps every
// 15 ms, and every loop below polls much faster than that.
constexpr uint32_t TICKS = 33868800 / 8;
constexpr uint32_t ms(uint32_t v) { return v * (TICKS / 1000); }
uint32_t s_ext, s_last;

uint32_t now() {
    uint32_t v = HW_U32(0xbf801120) & 0xffff;
    if (v < s_last) s_ext += 0x10000;
    s_last = v;
    return s_ext + v;
}
bool reached(uint32_t t) { return int32_t(now() - t) >= 0; }
unsigned toUs(uint32_t ticks) { return (ticks * 236u + 500u) / 1000u; }

// -------------------------------------------------------------- pad, port 1
// Interrupts are masked while the lens is driven, so the kernel's pad driver
// is not running. This one never waits: each call does at most one step.
#define SIO_DATA HW_U8(0xbf801040)
#define SIO_STAT HW_U16(0xbf801044)
#define SIO_MODE HW_U16(0xbf801048)
#define SIO_CTRL HW_U16(0xbf80104a)
#define SIO_BAUD HW_U16(0xbf80104e)

struct Pad {
    uint32_t next;
    unsigned step;
    uint8_t rx[5];
    bool released, stop;

    void reset() {
        next = now();
        step = 0;
        released = stop = false;
    }
    void poll() {
        static const uint8_t tx[5] = {0x01, 0x42, 0, 0, 0};
        if (!reached(next)) return;
        if (step == 0) {
            SIO_CTRL = 0x40;
            SIO_MODE = 0x0d;
            SIO_BAUD = 0x88;
            SIO_CTRL = 0x1003;
            while (SIO_STAT & 2) (void)SIO_DATA;
            next = now() + TICKS / 20000;  // 50 us
            step = 1;
            return;
        }
        if (step & 1) {
            SIO_DATA = tx[step >> 1];
            next = now() + TICKS / 10000;  // 100 us: 32 us of bits, then the pad's own delay
            step++;
            return;
        }
        rx[(step >> 1) - 1] = (SIO_STAT & 2) ? SIO_DATA : 0xff;
        SIO_CTRL = 0x1013;
        if (step < 10) {
            step++;
            return;
        }
        SIO_CTRL = 0;
        step = 0;
        next = now() + ms(15);
        if (rx[2] != 0x5a) return;
        bool any = (rx[3] & rx[4]) != 0xff;
        if (!any) released = true;
        if (any && released) stop = true;
    }
};
Pad s_pad;

// ------------------------------------------------------------------- drive
enum class Fail : uint8_t { None, MotorOn, Error, Timeout, WrongCause };

struct Drive {
    bool pending;
    uint32_t sent, busyFell;
    Fail fail;
    uint8_t lastSub, cause, resp[16], respLen;

    void drain() {
        respLen = 0;
        while ((CDROM_REG0_UC & 0x20) && respLen < 16) resp[respLen++] = CDROM_REG1_UC;
    }
    void quiet() {
        pending = false;
        fail = Fail::None;
        lastSub = cause = 0;
        uint32_t end = now() + ms(20);
        while (!reached(end)) {
            CDROM_REG0_UC = 1;
            if (CDROM_REG3_UC & 7) {
                drain();
                CDROM_REG3_UC = 0x1f;
            }
        }
        drain();
    }
    // Only called with nothing pending.
    void send(uint8_t cmd, const uint8_t* params, unsigned count) {
        CDROM_REG0_UC = 0;
        for (unsigned i = 0; i < count; i++) CDROM_REG2_UC = params[i];
        lastSub = count ? params[0] : 0;
        busyFell = 0;
        sent = now();
        CDROM_REG1_UC = cmd;
        CDROM_REG0_UC = 1;
        pending = true;
    }
    void test(uint8_t sub) { send(CDL_TEST, &sub, 1); }
    // Returns true once nothing is pending. Check `fail` afterwards.
    bool poll() {
        if (!pending) return true;
        if (!busyFell && !(CDROM_REG0_UC & 0x80)) busyFell = now() | 1;
        uint8_t c = CDROM_REG3_UC & 7;
        // The drive posts the cause while we poll it, and a read can catch an
        // acknowledge (3) half written as 1. Take it once two reads agree.
        for (uint8_t again; c && (again = CDROM_REG3_UC & 7) != c;) c = again;
        if (!c) {
            if (now() - sent < ms(100)) return false;
            fail = Fail::Timeout;
            pending = false;
            return true;
        }
        cause = c;
        if (!busyFell) busyFell = now() | 1;
        drain();
        CDROM_REG3_UC = 0x1f;
        pending = false;
        if (c == 5) {
            fail = Fail::Error;
        } else if (c != 3) {
            fail = Fail::WrongCause;
        }
        return true;
    }
    bool run(uint8_t cmd, const uint8_t* params, unsigned count) {
        send(cmd, params, count);
        while (!poll());
        return fail == Fail::None;
    }
    // CX(20): tracking off, sled off. CX(00): focus off.
    bool trackingOff() {
        static const uint8_t p[] = {0x50, 0x20};
        return run(CDL_TEST, p, 2);
    }
    bool focusOff() {
        static const uint8_t p[] = {0x50, 0x00};
        return run(CDL_TEST, p, 2);
    }
};
Drive s_drive;

enum Coil { Tracking, Focus };
constexpr uint8_t PAIRS[2][2] = {{0x13, 0x14}, {0x11, 0x12}};
bool coilOff(Coil coil) { return coil == Tracking ? s_drive.trackingOff() : s_drive.focusOff(); }

// Lens to the parking position, then nothing left driven. Keeps going on
// errors, and leaves the first failure in place for the screen.
void park() {
    auto keep = s_drive;
    static const uint8_t down = 0x12;
    s_drive.trackingOff();
    s_drive.run(CDL_TEST, &down, 1);
    uint32_t end = now() + ms(150);
    while (!reached(end));
    s_drive.focusOff();
    if (keep.fail != Fail::None) s_drive = keep;
}

// ------------------------------------------------------------------- pitch
// Half periods in 1/256 ticks, for MIDI notes 24 (C1) and up.
struct Pitches {
    static constexpr unsigned LOW = 24, COUNT = 64;
    uint32_t half[COUNT] = {};
    uint32_t tenths[COUNT] = {};
    constexpr Pitches() {
        double f = 32.70319566257483;
        for (unsigned i = 0; i < COUNT; i++) {
            half[i] = uint32_t(double(TICKS) * 256.0 / (2.0 * f) + 0.5);
            tenths[i] = uint32_t(f * 10.0 + 0.5);
            f *= 1.0594630943592953;
        }
    }
};
constexpr Pitches s_pitches;
constexpr uint32_t halfOf(unsigned hz) { return uint32_t(uint64_t(TICKS) * 256 / (2 * hz)); }

// ----------------------------------------------------------------- playing
struct Stats {
    uint32_t edges, late, dropped;
    uint32_t first, last;  // command pickup of the first and last edge
    unsigned tenthsHz() const {
        if (edges < 2 || first == last) return 0;
        // cycles / time, in 0.1 Hz: edges - 1 half periods over last - first.
        return ((edges - 1) * 50000u) / ((last - first) * 10 / (TICKS / 1000));
    }
};

// Drives the coil until `end`. half == 0 means as fast as the drive accepts.
// Edges are due at absolute times; one that is late goes out as soon as the
// drive is ready and does not move the ones after it. When a whole cycle was
// missed it is dropped, which keeps the direction of the push in phase.
bool tone(Coil coil, uint32_t half, uint32_t start, uint32_t end, Stats& s) {
    uint32_t due = start, frac = 0;
    unsigned dir = 0;
    bool counting = false;
    for (;;) {
        s_pad.poll();
        if (s_drive.pending) {
            if (!s_drive.poll()) continue;
            if (s_drive.fail != Fail::None) return false;
            if (!s.edges++) s.first = s_drive.busyFell;
            s.last = s_drive.busyFell;
        }
        if (s_pad.stop) return true;
        if (reached(end)) return true;
        if (half) {
            if (!reached(due)) continue;
            uint32_t behind = now() - due;
            if (behind > TICKS / 20000 && counting) s.late++;
            while (behind > (half >> 7)) {  // a full period
                frac += half * 2;
                due += frac >> 8;
                frac &= 0xff;
                behind -= half >> 7;
                s.dropped++;
            }
            frac += half;
            due += frac >> 8;
            frac &= 0xff;
        }
        counting = true;
        s_drive.test(PAIRS[coil][dir]);
        dir ^= 1;
    }
}

// The melody, in eighth notes. 0 ends the list.
struct Note {
    uint8_t pitch, eighths;
};
constexpr uint8_t D4 = 62, E4 = 64, Fs4 = 66, G4 = 67, A4 = 69, Bb4 = 70, C5 = 72, D5 = 74, Eb5 = 75, F5 = 77,
                  G5 = 79;
#define OSTINATO {Bb4, 2}, {A4, 1}, {Bb4, 1}, {G4, 2}
#define UPPER {D5, 2}, {C5, 1}, {D5, 1}, {Bb4, 2}
#define RUN {D4, 1}, {E4, 1}, {Fs4, 1}, {G4, 1}, {A4, 1}, {Bb4, 1}, {C5, 1}, {D5, 1}, {C5, 2}, {Bb4, 2}
constexpr Note s_tune[] = {
    OSTINATO, OSTINATO, OSTINATO, OSTINATO,                          //
    OSTINATO, OSTINATO, OSTINATO, OSTINATO,                          //
    UPPER, UPPER, UPPER, UPPER,                                      //
    {G5, 2}, {G5, 1}, {G5, 1}, {F5, 1}, {Eb5, 1},                    //
    {D5, 2}, {D5, 1}, {D5, 1}, {C5, 1}, {Bb4, 1},                    //
    {C5, 2}, {C5, 1}, {C5, 1}, {D5, 1}, {C5, 1},                     //
    {G4, 2}, {G4, 1}, {G4, 1}, {G4, 2},                              //
    RUN, RUN,                                                        //
    OSTINATO, OSTINATO, OSTINATO, OSTINATO,                          //
    {D5, 2}, {C5, 1}, {D5, 1}, {G4, 6}, {0, 0},
};
constexpr uint8_t TOP = G5;
constexpr uint32_t EIGHTH = TICKS * 3 / 16;  // 160 quarter notes a minute
constexpr uint32_t GAP = TICKS / 40;         // 25 ms of silence closes every note

#ifdef UNATTENDED
Stats s_notes[sizeof(s_tune) / sizeof(s_tune[0])];
#endif

bool tune(Coil coil, int down, Stats& s) {
    uint32_t start = now() + ms(50);
    unsigned pos = 0;
    for (const Note* n = s_tune; n->pitch; n++) {
        uint32_t t0 = start + pos * EIGHTH;
        pos += n->eighths;
        uint32_t t1 = start + pos * EIGHTH - GAP;
        // Every fourth bar, the last note gives up half its length to a rest.
        if (pos % 24 == 0) t1 -= n->eighths * EIGHTH / 2;
        while (!reached(t0)) s_pad.poll();
        Stats one = {};
        bool ok = tone(coil, s_pitches.half[n->pitch - down - Pitches::LOW], t0, t1, one);
        s.edges += one.edges;
        s.late += one.late;
        s.dropped += one.dropped;
        if (!ok) return false;
        if (s_pad.stop) return true;
#ifdef UNATTENDED
        s_notes[n - s_tune] = one;
#endif
        if (!coilOff(coil)) return false;
    }
    s.first = 0;
    s.last = 0;
    return true;
}

// ------------------------------------------------------------- calibration
constexpr unsigned SAMPLES = 256;
struct Calibration {
    uint32_t v[SAMPLES];
    unsigned count;
    uint32_t at(unsigned percent) const { return v[(count - 1) * percent / 100]; }
    // Back to back commands: the time from each write to its acknowledge.
    bool measure(Coil coil) {
        count = 0;
        for (unsigned i = 0; i < SAMPLES; i++) {
            s_drive.test(PAIRS[coil][i & 1]);
            while (!s_drive.poll());
            if (s_drive.fail != Fail::None) return false;
            uint32_t t = now() - s_drive.sent;
            unsigned j = count++;
            while (j && v[j - 1] > t) {
                v[j] = v[j - 1];
                j--;
            }
            v[j] = t;
        }
        return true;
    }
    // Smallest transposition whose top note leaves room for the slowest
    // command seen.
    int transpose() const {
        for (int d = 0; d <= 36; d++) {
            if ((s_pitches.half[TOP - d - Pitches::LOW] >> 8) >= at(100)) return d;
        }
        return 36;
    }
};
Calibration s_cal[2];

uint32_t enter() {
    uint32_t sr;
    asm volatile("mfc0 %0, $12; nop" : "=r"(sr));
    asm volatile("mtc0 %0, $12; nop; nop" : : "r"(sr & ~1u));
    HW_U32(0xbf801124) = 0x0200;
    s_last = HW_U32(0xbf801120) & 0xffff;
    s_ext = 0;
    s_pad.reset();
    s_drive.quiet();
    return sr;
}
void leave(uint32_t sr) {
    SIO_CTRL = 0;
    HW_U32(0xbf801070) = ~4u;  // drop the drive's interrupt, it was handled by polling
    asm volatile("mtc0 %0, $12; nop; nop" : : "r"(sr));
}

// GetStat twice, because the first one can still report an old lid opening.
bool ready() {
    if (!s_drive.run(CDL_NOP, nullptr, 0)) return false;
    if (!s_drive.run(CDL_NOP, nullptr, 0)) return false;
    if (s_drive.resp[0] & 0xe2) {
        s_drive.fail = Fail::MotorOn;
        return false;
    }
    return true;
}

// --------------------------------------------------------------- front end
enum Item { Hz50, Hz100, Hz200, Flat, Carol, ITEMS };
constexpr uint32_t ITEM_HALF[] = {halfOf(50), halfOf(100), halfOf(200), 0};

class App final : public psyqo::Application {
    void prepare() override;
    void createScene() override;

  public:
    psyqo::Font<1> m_font;
    psyqo::SimplePad m_input;
};

class Menu final : public psyqo::Scene {
    void start(StartReason) override;
    void frame() override;
    void button(psyqo::SimplePad::Button b);
    void play();
    void calibrate();
    void line(int y, bool lit, const char* format, ...);
    void showFail();

    int m_item = 0, m_coil = Tracking, m_extra = 0;
    int m_starting = 0;
    unsigned m_rest = 0;
    bool m_calibrated = false, m_stopped = false;
    uint8_t m_date[4] = {};
    Drive m_result = {};
    Stats m_stats = {};
    int m_played = -1;
    int down() const { return s_cal[m_coil].transpose() + m_extra; }
};

App s_app;
Menu s_menu;

void App::prepare() {
    psyqo::GPU::Configuration config;
    config.set(psyqo::GPU::Resolution::W320)
        .set(psyqo::GPU::VideoMode::AUTO)
        .set(psyqo::GPU::ColorMode::C15BITS)
        .set(psyqo::GPU::Interlace::PROGRESSIVE);
    gpu().initialize(config);
}
void App::createScene() {
    m_font.uploadSystemFont(gpu());
    m_input.initialize();
    pushScene(&s_menu);
}

void Menu::start(StartReason) {
    s_app.m_input.setOnEvent([this](auto event) {
        if (event.type == psyqo::SimplePad::Event::ButtonPressed && event.pad == psyqo::SimplePad::Pad1) {
            button(event.button);
        }
    });
}

void Menu::button(psyqo::SimplePad::Button b) {
    if (m_starting) return;
    switch (b) {
        case psyqo::SimplePad::Up:
            m_item = (m_item + ITEMS - 1) % ITEMS;
            break;
        case psyqo::SimplePad::Down:
            m_item = (m_item + 1) % ITEMS;
            break;
        case psyqo::SimplePad::Square:
            m_coil ^= 1;
            m_extra = 0;
            break;
        case psyqo::SimplePad::L1:
            if (m_calibrated && down() < 36) m_extra++;
            break;
        case psyqo::SimplePad::R1:
            if (m_extra) m_extra--;
            break;
        case psyqo::SimplePad::Cross:
            if (!m_rest) m_starting = 4;
            break;
        default:
            break;
    }
}

void Menu::calibrate() {
    static const uint8_t version = 0x20;
    if (!ready()) return;
    if (!s_drive.run(CDL_TEST, &version, 1)) return;
    __builtin_memcpy(m_date, s_drive.resp, 4);
    if (!s_cal[Tracking].measure(Tracking)) return;
    if (!s_drive.trackingOff()) return;
    if (!s_cal[Focus].measure(Focus)) return;
    m_calibrated = true;
}

void Menu::play() {
    uint32_t sr = enter();
    m_stats = {};
    m_played = m_item;
    bool moved = !m_calibrated;
    if (!m_calibrated) calibrate();
    if (m_calibrated && s_drive.fail == Fail::None && ready()) {
        moved = true;
        Coil coil = Coil(m_coil);
        if (m_item == Carol) {
            tune(coil, down(), m_stats);
        } else {
            uint32_t t = now() + ms(5);
            tone(coil, ITEM_HALF[m_item], t, t + 3 * TICKS, m_stats);
        }
    }
    if (moved && s_drive.fail != Fail::MotorOn) park();
    m_result = s_drive;
    m_stopped = s_pad.stop;
    // Let go of the stop button before the menu sees it.
    leave(sr);
    m_rest = m_item == Carol ? 600 : 180;
}

void Menu::line(int y, bool lit, const char* format, ...) {
    static const psyqo::Color WHITE = {{.r = 255, .g = 255, .b = 255}};
    static const psyqo::Color GRAY = {{.r = 96, .g = 96, .b = 96}};
    va_list ap;
    va_start(ap, format);
    s_app.m_font.vprintf(s_app.gpu(), {{.x = 16, .y = int16_t(8 + y * 16)}}, lit ? WHITE : GRAY, format, ap);
    va_end(ap);
}

void Menu::showFail() {
    switch (m_result.fail) {
        case Fail::None:
            break;
        case Fail::MotorOn:
            line(11, true, "Drive is busy (status %02x).", m_result.resp[0]);
            line(12, true, "Take the disc out, wait, retry.");
            break;
        case Fail::Error:
            line(11, true, "Drive error on 19h,%02xh: %02x %02x", m_result.lastSub, m_result.resp[0],
                 m_result.resp[1]);
            line(12, true, "Stopped.");
            break;
        case Fail::Timeout:
            line(11, true, "No answer to 19h,%02xh. Stopped.", m_result.lastSub);
            break;
        case Fail::WrongCause:
            line(11, true, "Odd answer %d to 19h,%02xh.", m_result.cause, m_result.lastSub);
            line(12, true, "Stopped.");
            break;
    }
}

void Menu::frame() {
    if (m_starting == 1) {
        play();
        m_starting = 0;
    }
    if (m_rest) m_rest--;
    s_app.gpu().clear();
    line(0, true, "CD LENS TONES");
    if (m_starting) {
        m_starting--;
        line(3, true, m_item == Carol ? "Playing the tune." : "Playing 3 seconds.");
        line(5, true, "Any button stops it.");
        return;
    }
    static const char* const names[] = {"50 Hz", "100 Hz", "200 Hz", "As fast as it goes", "Carol of the Bells"};
    for (int i = 0; i < ITEMS; i++) line(1 + i, i == m_item, "%c %s", i == m_item ? '>' : ' ', names[i]);
    line(6, true, "Coil: %s", m_coil == Tracking ? "tracking (in/out)" : "focus (up/down)");
    if (m_calibrated) {
        const auto& c = s_cal[m_coil];
        line(7, true, "Tune: %d semitones down", down());
        line(8, true, "Command: %d us, slowest %d us", toUs(c.at(50)), toUs(c.at(100)));
    } else {
        line(7, false, "First start measures the drive");
    }
    if (m_played >= 0 && m_result.fail == Fail::None) {
        unsigned hz = m_stats.tenthsHz();
        if (m_played == Carol) {
            line(9, true, "Last: tune%s", m_stopped ? ", stopped" : "");
        } else {
            line(9, true, "Last: measured %d.%d Hz", hz / 10, hz % 10);
        }
        line(10, true, "Late pushes %d of %d, lost %d", m_stats.late, m_stats.edges, m_stats.dropped * 2);
    }
    showFail();
    if (m_rest) {
        line(13, false, "Resting the coil...");
    } else {
        line(13, false, "X start  [] coil  L1/R1 pitch");
    }
}

#ifdef UNATTENDED
void dumpFail(const char* where) {
    ramsyscall_printf("%s fail=%d cause=%d sub=%02x len=%d resp=%02x %02x\n", where, int(s_drive.fail), s_drive.cause,
                      s_drive.lastSub, s_drive.respLen, s_drive.resp[0], s_drive.resp[1]);
}
void rest(unsigned v) {
    uint32_t end = now() + ms(v);
    while (!reached(end));
}
int unattended() {
    static const uint8_t version = 0x20;
    uint32_t sr = enter();
    ramsyscall_printf("LENS-START\n");
    if (!ready()) {
        dumpFail("ready");
        ramsyscall_printf("LENS-DONE refused\n");
        leave(sr);
        return 1;
    }
    ramsyscall_printf("stat %02x\n", s_drive.resp[0]);
    s_drive.run(CDL_TEST, &version, 1);
    ramsyscall_printf("version %02x %02x %02x %02x\n", s_drive.resp[0], s_drive.resp[1], s_drive.resp[2],
                      s_drive.resp[3]);
    bool ok = true;
    for (int c = 0; ok && c < 2; c++) {
        ok = s_cal[c].measure(Coil(c));
        if (!ok) break;
        const auto& k = s_cal[c];
        ok = coilOff(Coil(c));
        ramsyscall_printf("coil %d n=%d us min %d p50 %d p90 %d p99 %d max %d transpose %d\n", c, k.count,
                          toUs(k.at(0)), toUs(k.at(50)), toUs(k.at(90)), toUs(k.at(99)), toUs(k.at(100)),
                          k.transpose());
        rest(500);
    }
    static const uint32_t halves[] = {halfOf(50), halfOf(100), halfOf(200), halfOf(300), halfOf(350), halfOf(400), 0};
    static const int hz[] = {50, 100, 200, 300, 350, 400, 0};
    for (int c = 0; ok && c < 2; c++) {
        for (unsigned i = 0; ok && i < 7; i++) {
            Stats s = {};
            uint32_t t = now() + ms(5);
            ok = tone(Coil(c), halves[i], t, t + TICKS, s) && coilOff(Coil(c));
            unsigned v = s.tenthsHz();
            ramsyscall_printf("coil %d tone %d got %d.%d late %d/%d drop %d\n", c, hz[i], v / 10, v % 10, s.late,
                              s.edges, s.dropped);
            rest(700);
        }
    }
    if (ok) {
        Stats s = {};
        uint32_t t = now();
        ok = tune(Tracking, s_cal[Tracking].transpose(), s);
        ramsyscall_printf("tune ok=%d ms %d late %d/%d drop %d\n", ok, (now() - t) / ms(1), s.late, s.edges,
                          s.dropped);
        for (const Note* n = s_tune; n->pitch; n++) {
            const auto& one = s_notes[n - s_tune];
            int pitch = n->pitch - s_cal[Tracking].transpose();
            unsigned got = one.tenthsHz(), want = s_pitches.tenths[pitch - Pitches::LOW];
            ramsyscall_printf("N %d want %d.%d got %d.%d late %d/%d drop %d\n", pitch, want / 10, want % 10, got / 10,
                              got % 10, one.late, one.edges, one.dropped);
        }
    }
    if (!ok) dumpFail("run");
    park();
    dumpFail("park");
    s_drive.run(CDL_NOP, nullptr, 0);
    ramsyscall_printf("stat after %02x\nLENS-DONE ok=%d\n", s_drive.resp[0], ok);
    leave(sr);
    return 0;
}
#endif

}  // namespace

#ifdef UNATTENDED
int main() { return unattended(); }
#else
int main() { return s_app.run(); }
#endif
