#include <SDL2/SDL.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "controls.h"
#include "graphics.h"
#include "ffb.h"
#include "screenshot.h"
#include "utils.h"

volatile int virtual_test_button = 0;
volatile int virtual_coin1 = 0;
volatile int virtual_start1 = 0;
volatile int virtual_service = 0;
volatile int virtual_view = 0;
volatile int virtual_siren = 0;
volatile int virtual_volume_up = 0;
volatile int virtual_volume_down = 0;
/*
 * Starts PRESSED (motion platform disabled), matching the real cabinet:
 * the physical E-STOP is pushed in by default and the operator has to
 * pull it out before the platform arms. Toggle with E.
 */
volatile int virtual_estop = 1;
volatile int virtual_steer_left = 0;
volatile int virtual_steer_right = 0;
volatile int virtual_steer_axis = 0; /* left stick X, -32768..32767; 0 = use keys */
volatile int virtual_accel_axis = -1; /* R2, 0..255; -1 = use keys/dpad */
volatile int virtual_brake_axis = -1; /* L2, 0..255; -1 = use keys/dpad */
volatile int virtual_accel = 0;
volatile int virtual_brake = 0;
volatile int virtual_gear_up = 0;
volatile int virtual_gear_down = 0;
volatile int input_thread_running = 0;

/* Neutral/idle byte for the wheel pot (port 0x44) and full-deflection step. */
#define WHEEL_CENTER 0x80
#define WHEEL_DEFLECT 0x60

static int pad_wheel_offset(int *offset);
static int accel_value(void);
static int brake_value(void);

static pthread_t input_thread;

/*
 * readTest__14G3Dintf_mandos is dead code at runtime (only reachable from a
 * test-mode I/O diagnostics sub-screen), so this hook is kept for that
 * screen's sake but is NOT what makes the TEST switch work in-game. The
 * real path is controls_read_port() below, hooked over inport().
 */
int controls_read_test_button(void *self)
{
    (void)self;

    static int previous = 0;
    int current = virtual_test_button != 0;
    int pressed = current && !previous;

    previous = current;
    return pressed;
}

/*
 * Replaces iolinux::inport(port, &value), the single syscall wrapper the
 * game uses to read its JAMMA I/O board (custom syscalls 0xe6/0xe7 that
 * don't exist on modern Linux, so the real calls always fail).
 *
 * UpdateControllers() polls this every frame for ports 0x40-0x47 and feeds
 * the decoded bits into the game's Flancos()/Nivel() input state, which
 * MainLoop and every menu read from, plus two analog pot channels used
 * directly (not through Flancos/Nivel) for the wheel and pedals.
 *
 * Findings below are from static analysis of the port-decode logic,
 * corrected against live testing on the in-game "CONTROLS TEST" screen
 * (test_io) - the static guesses for View/Siren/Break Pedal/Gas Pedal
 * were wrong (source order doesn't match on-screen order the way we
 * assumed) and have been fixed up from what was actually observed:
 *
 *   Port 0x40 (digital, active-low unless noted):
 *     bit4 (0x10) -> Break Pedal, a floor-position microswitch. This is
 *                    DIGITAL only - the pedal has no analog readout on
 *                    the CONTROLS TEST screen, unlike the accelerator.
 *                    Wired to virtual_brake (same key as the analog
 *                    brake on port 0x46).
 *     bit5 (0x20) -> Flancos(2,0x2000)  START / menu confirm. ClaxonCar
 *                    (the horn sound) also fires off Nivel(2,0x2000) -
 *                    same physical switch as START.
 *     bit6 (0x40) -> Nivel(2,0x4000), ACTIVE-HIGH. Security/E-STOP - the
 *                    motion platform "safety circuit OK" line. MainLoop's
 *                    Ramas state machine only shows the flashing "pull
 *                    the emergency stop" reminder while this bit reads 0.
 *                    virtual_estop starts at 1 (button pressed in /
 *                    platform disabled) so the game boots into that state
 *                    like the real cabinet; press E to arm the platform.
 *
 *   Port 0x41 (digital, active-low) - operator service panel, read
 *   directly (not through the analog wheel/pedal path):
 *     bit0 (0x01) -> Flancos(0,0x40) = View. Confirmed live: this is also
 *                    what testGetUserEntry() (test_main_menu's cursor
 *                    input) reads as one direction of test-menu nav, so
 *                    View doubles as a menu button - matches a wheel
 *                    cabinet with no dedicated joystick.
 *     bit1 (0x02) -> Flancos(0,0x20) = Siren. Also read by
 *                    testGetUserEntry() as the other nav direction.
 *     bit2 (0x04) -> Flancos(0,0x10), used as a select/activate button in
 *                    some test sub-screens (e.g. SoundTest) - not one of
 *                    the ten CONTROLS TEST items.
 *     bit3 (0x08) -> Nivel(3,0x1000)  Coin Chute 1 (raw coin switch pulse)
 *     bit4 (0x10) -> Nivel(4,0x1000)  Coin Chute 2
 *
 *   Port 0x42 (keyboard-scancode-style byte, debounced by the game itself
 *   over a few consecutive polls): 0x10 = Service (also adds a credit via
 *   ControlCoins - standard JAMMA "service credit" behaviour), 0x14 =
 *   Test, 0x18 = Volume up, 0x1c = Volume down. None of these have a
 *   dedicated switch bit - this looks like a built-in manufacturer
 *   debug/service input path layered on top of the raw switches.
 *
 *   Ports 0x44/0x45/0x46 (raw 0-255 analog, fed straight into the POTE
 *   calibration struct, not through Flancos/Nivel):
 *     0x44 -> wheel  (INVERTED: game stores 0xFF - raw; center ~0x80)
 *     0x45 -> accelerator pedal (raw, uninverted) - Gas Pedal's readout
 *             on the CONTROLS TEST screen, confirmed showing 255 when held
 *     0x46 -> brake pedal (raw, uninverted) - no on-screen readout, but
 *             presumably used for actual braking force during gameplay
 *
 * Service (port 0x42 scancode 0x10) still doesn't light up in testing
 * despite going through the exact same keyboard-scancode mechanism as
 * Test (scancode 0x14) and Volume (0x18/0x1c), which do work - still
 * unexplained.
 */
int controls_read_port(void *self, int port, char *value)
{
    (void)self;

    unsigned char v;

    switch (port)
    {
    case 0x40:
        v = 0xFF;
        if (virtual_start1)
        {
            v &= (unsigned char)~0x20; /* bit5 = START (also the horn/siren sound), active-low */
        }
        if (virtual_brake)
        {
            v &= (unsigned char)~0x10; /* bit4 = Break Pedal floor microswitch, active-low */
        }
        if (virtual_estop)
        {
            v &= (unsigned char)~0x40; /* bit6 = safety circuit, active-HIGH: clear to simulate E-STOP pressed */
        }
        break;

    case 0x41:
        v = 0xFF;
        if (virtual_view)
        {
            v &= (unsigned char)~0x01; /* bit0 = View, active-low */
        }
        if (virtual_siren)
        {
            v &= (unsigned char)~0x02; /* bit1 = Siren, active-low */
        }
        if (virtual_service)
        {
            v &= (unsigned char)~0x04; /* bit2 = select/activate (test sub-screens), active-low */
        }
        break;

    case 0x42:
        if (virtual_test_button)
        {
            v = 0x14; /* keyboard-scancode-style TEST */
        }
        else if (virtual_coin1)
        {
            v = 0x10; /* keyboard-scancode-style SERVICE (also adds a credit) */
        }
        else if (virtual_volume_up)
        {
            v = 0x18; /* keyboard-scancode-style VOLUME UP */
        }
        else if (virtual_volume_down)
        {
            v = 0x1c; /* keyboard-scancode-style VOLUME DOWN */
        }
        else
        {
            v = 0x00;
        }
        break;

    case 0x44:
    {
        int off;
        if (pad_wheel_offset(&off)) { v = WHEEL_CENTER - off; break; }
    }
        /* Port 0x44 is stored inverted (0xFF - raw) by the game, so we
         * invert our steering sense here too - this was backwards before. */
        v = WHEEL_CENTER;
        if (virtual_steer_left)
        {
            v = WHEEL_CENTER + WHEEL_DEFLECT;
        }
        else if (virtual_steer_right)
        {
            v = WHEEL_CENTER - WHEEL_DEFLECT;
        }
        break;

    case 0x45:
        v = accel_value();
        break;

    case 0x46:
        v = brake_value();
        break;

    default:
        v = 0xFF;
        break;
    }

    if (value)
    {
        *value = (char)v;
    }

    return 0;
}

/* ============================ Ring Riders (joc2003) ============================
 *
 * Ring Riders uses a newer G3D engine whose I/O all funnels through two
 * free functions, both wrapping Gaelco-custom Linux syscalls that don't
 * exist here - we detour both (see preload.c):
 *
 *   iogaelco_inport(int port, char *value)      - syscall 0xe6, legacy path
 *   iogaelco_intf_command(int cmd, int *value)  - syscall 0xe9, live path
 *
 * The only caller that matters at runtime is G3Dintf_mandos::
 * UpdateControllersNew(), which every frame calls intf_command(0x08, &ch)
 * for ch = 0, 1, 4, 5, 6, 7, 8 (confirmed live with GAELCO_RR_LOG=1): it
 * writes the channel number into *value and reads that channel's value
 * back as the *return value*. From its disassembly:
 *
 *   ch 0 : digital bank A. Every bit reads active-LOW except bit6, which
 *          is active-HIGH and is the safety-circuit-OK line (also what
 *          readSecurityRealTime() tests, and what the E-STOP gates).
 *          bit5 clear -> START.
 *   ch 1 : digital bank B, active-low. bit0 -> View, bit1 -> Siren/horn,
 *          bits 2 and 3 both plausibly -> Coin (we clear both; harmless
 *          either way since nothing else uses those bits here).
 *   ch 4 : throttle, ch 5 : brake - both returned INVERTED, the game
 *          computes 0xff - x itself.
 *   ch 6, ch 7 : read a *second* time later in the same function and
 *          compared against their previous poll - a rising value there
 *          is treated as electromechanical coin-meter pulses and drives
 *          the credit counter. We keep a monotonically increasing count
 *          and return it on ch 6 for that reason (steering, if it lives
 *          on these channels at all, still needs to be confirmed against
 *          gameplay - not attract mode - since coin-in and start could
 *          not be visually verified here: see the session notes).
 *   ch 8 : further analog axis - centred/neutral is fine.
 *
 * readTest() reads iolinux::inport(0x41) and treats bit1 (0x02) clear as
 * "TEST held".
 */
static volatile unsigned int rr_coin_counter = 0;

/* Called from controls_handle_event() on the coin key's rising edge. */
void ringriders_coin_pulse(void)
{
    rr_coin_counter++;
}

int ringriders_inport(int port, char *value)
{
    unsigned char v = 0xFF;

    if (port == 0x41)
    {
        if (virtual_test_button)
        {
            v &= (unsigned char)~0x02; /* TEST, active-low bit1 */
        }
        if (virtual_service)
        {
            v &= (unsigned char)~0x04;
        }
    }

    if (value)
    {
        *value = (char)v;
    }

    return 0;
}

static int ringriders_channel_value(int channel);

/* Calibration state of one analog input (min/max learned as it moves). */
struct tc_pote { int min, raw, max; float norm; };

/* Ring Riders learns the lean pot's range the same way as Tokyo Cop's wheel
 * (see tokyocop_ini_potes); widen it to the virtual handlebar's whole,
 * symmetric range so a light push isn't full lean and the bike can't pull. */
static void ringriders_learn_lean(void)
{
    struct tc_pote *lean = (struct tc_pote *)0x087e74a0;
    int lo = WHEEL_CENTER - WHEEL_DEFLECT + 7, hi = WHEEL_CENTER + WHEEL_DEFLECT - 7;
    if (lean->min > lo) lean->min = lo;
    if (lean->max < hi) lean->max = hi;
}

int ringriders_intf_command(int cmd, int *value)
{
    ringriders_learn_lean();

    /* Output channels (G3Dintf_ports): 4/5 drive the handlebar motor one way
     * or the other, 6/7 the vibrator. */
    if (cmd == 0x09 && value)
    {
        static int motor[2];
        int ch = value[0], v = value[1] & 0xFF;
        if (ch == 4 || ch == 5) { motor[ch - 4] = v; ffb_set_motor((motor[1] - motor[0]) / 255.0f); }
        else if (ch == 6 || ch == 7) ffb_set_vibration(v / 255.0f);
        return 0;
    }
    static int rr_log_enabled = -1;

    if (rr_log_enabled < 0)
    {
        rr_log_enabled = getenv("GAELCO_RR_LOG") ? 1 : 0;
    }

    /*
     * The operator-settings block ("sw" @ 0x8367100) is normally loaded
     * from the cabinet's DIP switches / NVRAM over the JAMMA I/O board.
     * With no real board every byte reads back zero, which leaves the
     * credit/canStart state machine unable to ever start a game (0 credits
     * per coin, and the security/credit gate never opens). Force
     * free-play and a zero credit requirement each frame so the game is
     * actually playable. Guarded by CRC so it only touches Ring Riders.
     */
    if (getGameCRC32() == RING_RIDERS)
    {
        *(volatile int *)0x8367120 = 1;          /* freePlay      */
        *(volatile unsigned char *)0x8367106 = 0; /* minCredits    */
        *(volatile unsigned char *)0x8367107 = 0; /* creditsNeeded */
    }

    int rr_log = cmd == 8 && rr_log_enabled;
    int rr_channel_in = value ? *value : -1;

    if (cmd != 0x08 || value == NULL)
    {
        /* Sound / RS485 / misc commands: report success, no payload, so
         * the engine stops logging "Parametro incorrecto" every frame. */
        return 0;
    }

    int result = ringriders_channel_value(*value);

    if (rr_log)
    {
        fprintf(stderr, "[controls][rr] channel=%d -> 0x%02x (coin_counter=%u)\n",
            rr_channel_in, result & 0xFF, rr_coin_counter);
    }

    return result;
}

static int ringriders_channel_value(int channel)
{
    switch (channel)
    {
    case 0: /* digital bank A, active-low except bit6 */
    {
        unsigned int v = 0xFF;

        if (virtual_start1)
        {
            v &= ~0x20u; /* START */
        }
        if (!virtual_estop)
        {
            /* bit6 SET = safety circuit OK (E-STOP released). */
        }
        else
        {
            v &= ~0x40u; /* E-STOP engaged -> clear the safety bit */
        }
        return (int)v;
    }

    case 1: /* digital bank B, active-low */
    {
        unsigned int v = 0xFF;

        if (virtual_view)
        {
            v &= ~0x01u;
        }
        if (virtual_siren)
        {
            v &= ~0x02u;
        }
        if (virtual_coin1)
        {
            v &= ~0x0Cu; /* both coin bits (2 and 3) */
        }
        return (int)v;
    }

    case 4: /* best-guess analog steering/lean axis - game inverts (0xff - x) */
    {
        int off;
        if (pad_wheel_offset(&off)) return 0xFF - (WHEEL_CENTER + off);
    }
        if (virtual_steer_left && !virtual_steer_right)
        {
            return 0xFF - 0x20; /* -> game sees 0x20 */
        }
        if (virtual_steer_right && !virtual_steer_left)
        {
            return 0xFF - 0xE0; /* -> game sees 0xE0 */
        }
        return 0xFF - 0x80; /* centred */

    case 5: /* analog throttle (accel raises, brake lowers) - game inverts */
    {
        int a = accel_value(), b = brake_value();
        int throttle = 0x40; /* idle */
        if (b > 0) throttle = 0x40 - (b * 0x40) / 0xFF;
        else if (a > 0) throttle = 0x40 + (a * (0xFF - 0x40)) / 0xFF;
        return 0xFF - throttle;
    }

    case 6: /* coin meter pulse counter, chute 1 */
        return (int)(rr_coin_counter & 0xFF);

    case 7: /* coin meter pulse counter, chute 2 (unused) */
    case 8:
        return 0x00;

    default:
        return 0x00;
    }
}

/* ==================== Championship Tuning Race (joc2004) =====================
 *
 * CTR's I/O funnels through the same two Gaelco-syscall free functions as
 * Ring Riders - we detour both (see preload.c):
 *
 *   iogaelco_inport(int port, char *value)      - syscall 0xe6, legacy path
 *   iogaelco_intf_command(int cmd, int *value)  - syscall 0xe9, live path
 *
 * Mandos::readControls() (0x081895f0) polls intf_command every frame:
 *
 *   intf_command(0x08, &ch) for ch in {0,2,4,5,6,7,8}: writes the channel
 *   number into *value and reads that channel back as the return value.
 *     ch 0 : digital button bank. Active-LOW except bit6, which is
 *            active-HIGH and is the motion-platform safety-circuit-OK line
 *            (Test::procesaMenuMotion reads Nivel(2,0x4000) from it).
 *            Decoded bits (confirmed against the Flancos()/Nivel() callers):
 *              bit2 (0x04) -> Flancos(2,0x2000)  START / menu confirm
 *              bit3 (0x08) -> Flancos(2,0x40)    change camera / VIEW
 *              bit4 (0x10) -> Flancos(0,0x20)    in-race button (gear up)
 *              bit5 (0x20) -> Flancos(0,0x10)    in-race button (gear down)
 *              bit6 (0x40) -> Nivel(2,0x4000)    safety OK (E-STOP released)
 *     ch 2 : operator keypad / menu-nav scancode, 0x10..0x1f, 0 = idle.
 *     ch 4 : steering pot, 0..255. readControls stores 0xFF - raw, so 0x80
 *            raw is centre.
 *     ch 5 : accelerator pedal pot, 0..255.
 *     ch 6 : brake pedal pot, 0..255 (via intf_command(0x08,&6)).
 *     ch 7 : gearbox / clutch analog axis, centred ~0x80.
 *     ch 8 : further analog axis, centred ~0x80.
 *
 *   intf_command(0x06, &x) and intf_command(0x07, &x): electromechanical
 *   coin-meter pulse counters for chutes 1 and 2. readControls diffs each
 *   against its previous poll and multiplies the rise by coins-per-credit
 *   to drive the credit counter, exactly like Ring Riders' ch 6/7.
 *
 * Sound / RS485 / camera / DAC commands go through intf_command with other
 * cmd values - we return 0 for those so the engine stops logging.
 */
static volatile unsigned int cr_coin_counter = 0;

/* Called from controls_handle_event() on the coin key's rising edge. */
void champrace_coin_pulse(void)
{
    cr_coin_counter++;
}

int champrace_inport(int port, char *value)
{
    (void)port;

    if (value)
    {
        *value = (char)0xFF; /* JAMMA inputs idle high; CTR reads everything via intf_command */
    }

    return 0;
}

static int champrace_channel_value(int channel)
{
    switch (channel)
    {
    case 0: /* digital buttons, active-low except bit6 (active-high safety) */
    {
        unsigned int v = 0xFF;

        if (virtual_start1)
        {
            v &= ~0x04u; /* START / confirm */
        }
        if (virtual_view)
        {
            v &= ~0x08u; /* change camera / VIEW */
        }
        if (virtual_gear_up)
        {
            v &= ~0x10u;
        }
        if (virtual_gear_down)
        {
            v &= ~0x20u;
        }
        if (virtual_estop)
        {
            v &= ~0x40u; /* E-STOP pressed -> clear the active-high safety bit */
        }
        return (int)v;
    }

    case 2: /* operator keypad / menu-nav scancode, 0 = idle */
        return 0x00;

    case 4: /* steering pot - game stores 0xFF - raw, so 0x80 raw = centre; higher raw steers left */
    {
        int off;
        if (pad_wheel_offset(&off)) return WHEEL_CENTER - off;
    }
        if (virtual_steer_left && !virtual_steer_right)
        {
            return WHEEL_CENTER + WHEEL_DEFLECT;
        }
        if (virtual_steer_right && !virtual_steer_left)
        {
            return WHEEL_CENTER - WHEEL_DEFLECT;
        }
        return WHEEL_CENTER;

    case 5: /* accelerator pedal pot */
        return accel_value();

    case 6: /* brake pedal pot (also the chute-1 coin counter via cmd 0x06) */
        return brake_value();

    case 7: /* gearbox / clutch analog axis - neutral centred */
    case 8:
        return 0x80;

    default:
        return 0x00;
    }
}

/* Mandos::readControls learns the wheel's range from the furthest it has
 * seen (min/max start at 0xF0/0x0E and creep out 2 a frame) and centres on
 * the middle of it, so steering further one way than the other made the car
 * pull at rest. Pin the range to the virtual wheel's whole travel, 3 inside
 * it so the game never moves it, which centres it on the rest position. */
static void champrace_learn_wheel(void)
{
    volatile int *wheel = (volatile int *)0x0a009260; /* min, raw, max, normalised */
    wheel[0] = 0xFF - (WHEEL_CENTER + WHEEL_DEFLECT) + 3;
    wheel[2] = 0xFF - (WHEEL_CENTER - WHEEL_DEFLECT) - 3;
}

int champrace_intf_command(int cmd, int *value)
{
    static int cr_log_enabled = -1;

    if (cr_log_enabled < 0)
    {
        cr_log_enabled = getenv("GAELCO_CTR_LOG") ? 1 : 0;
    }

    /*
     * The operator settings block (Switch::sw @ 0x8a8a2e0) and
     * creditosMinimosParaEmpezar (0x866e6b0) are normally populated from
     * the cabinet's NVRAM / DIP switches over the JAMMA board. With no
     * board the credit gate can end up requiring a credit that can never
     * be inserted. Force a zero credit requirement each frame so the game
     * is playable; guarded by CRC so it only touches this title.
     */
    if (getGameCRC32() == CHAMPIONSHIP_TUNING_RACE)
    {
        *(volatile int *)0x866e6b0 = 0; /* creditosMinimosParaEmpezar */
        champrace_learn_wheel();
    }

    if (cmd == 0x06)
    {
        int c = (int)(cr_coin_counter & 0xFF);

        if (value)
        {
            *value = c;
        }

        return c; /* chute-1 coin-meter pulse count */
    }

    if (cmd == 0x07)
    {
        if (value)
        {
            *value = 0;
        }

        return 0; /* chute-2 coin-meter pulse count (unused) */
    }

    /* Output channels: 4/5 drive the wheel motor (4 pushes left, 5 right). */
    if (cmd == 0x09 && value)
    {
        static int motor[2];
        int ch = value[0], v = value[1] & 0xFF;
        if (ch == 4 || ch == 5) { motor[ch - 4] = v; ffb_set_motor((motor[1] - motor[0]) / 255.0f); }
        return 0;
    }

    if (cmd == 0x14)
    {
        /* IOFrontal::getSteerSpeed(): the wheel encoder's speed, centred on
         * 0x80. Answering 0 read as the wheel spinning one way at full speed
         * every frame and pulled the car to one side. */
        return 0x80;
    }

    if (cmd != 0x08 || value == NULL)
    {
        /* Sound / RS485 / camera / DAC etc. - report success, no payload. */
        return 0;
    }

    int channel_in = *value;
    int result = champrace_channel_value(channel_in);

    if (cmd == 0x08 && cr_log_enabled)
    {
        fprintf(stderr, "[controls][ctr] channel=%d -> 0x%02x (coins=%u)\n",
                channel_in, result & 0xFF, cr_coin_counter);
    }

    return result;
}

/*
 * Tokyo Cop's outputs go through iolinux::outport(); G3Dintf_ports::set_motor
 * drives the wheel motor on port 0x44 (pushing right) or 0x45 (left).
 */
int tokyocop_outport(void *self, int port, char *value)
{
    static int motor[2];
    (void)self;
    if (value && (port == 0x44 || port == 0x45))
    {
        motor[port - 0x44] = (unsigned char)*value;
        ffb_set_motor((motor[0] - motor[1]) / 255.0f);
    }
    return 0;
}

/*
 * Tokyo Cop learns each pot's range as it moves (ProcesaPotes widens a min/max
 * one step per frame) and steers by its midpoint, so a stick flicked further
 * one way than the other pulls the car until the range evens out; a pedal
 * likewise reads full at a partial press until it has been floored. Start the
 * wheel (pot 0, stored inverted from port 0x44) and the pedals (pots 1-2) with
 * their whole range already learned; ProcesaPotes keeps a margin of 7.
 */
void tokyocop_ini_potes(void)
{
    struct tc_pote *pote = (struct tc_pote *)0x08adabe0;
    for (int i = 0; i < 4; i++)
    {
        pote[i].min = 0x8e;
        pote[i].raw = 0x80;
        pote[i].max = 0x72;
        pote[i].norm = 0.0f;
    }
    pote[0].min = 0xFF - (WHEEL_CENTER + WHEEL_DEFLECT) + 7;
    pote[0].max = 0xFF - (WHEEL_CENTER - WHEEL_DEFLECT) - 7;
    for (int i = 1; i <= 2; i++) /* pedals, 0x00 released to 0xFF floored */
    {
        pote[i].min = 0x00 + 7;
        pote[i].max = 0xFF - 7;
    }
}

/*
 * Game controller support. The loader was keyboard-only; batocera is
 * controller-driven. Open any SDL game controllers (SDL reads batocera's
 * SDL_GAMECONTROLLERCONFIG) and drive the same virtual_* inputs. The left
 * stick gives proportional steering; when it is inside the deadzone we fall
 * back to the digital (keyboard) steering so both keep working.
 */
#define PAD_AXIS_DEADZONE 8000

/* Returns 1 and a signed wheel offset (-WHEEL_DEFLECT..WHEEL_DEFLECT, negative
 * = stick held left) when the analog steering is active, else 0. */
static int pad_wheel_offset(int *offset)
{
    int a = virtual_steer_axis;
    if (a < -PAD_AXIS_DEADZONE || a > PAD_AXIS_DEADZONE)
    {
        /* Ramp from zero at the deadzone edge, symmetric both ways. */
        int m = (a < 0 ? -a : a) - PAD_AXIS_DEADZONE;
        if (m > 32767 - PAD_AXIS_DEADZONE) m = 32767 - PAD_AXIS_DEADZONE;
        int o = (m * WHEEL_DEFLECT + (32767 - PAD_AXIS_DEADZONE) / 2) / (32767 - PAD_AXIS_DEADZONE);
        *offset = a < 0 ? -o : o;
        return 1;
    }
    *offset = 0;
    return 0;
}

/* Pedal value 0..0xFF: analog trigger when active, else the digital key/dpad. */
static int accel_value(void)
{
    return virtual_accel_axis >= 0 ? virtual_accel_axis : (virtual_accel ? 0xFF : 0x00);
}

static int brake_value(void)
{
    return virtual_brake_axis >= 0 ? virtual_brake_axis : (virtual_brake ? 0xFF : 0x00);
}

void controls_open_gamepads(void)
{
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0)
    {
        fprintf(stderr, "[controls] gamecontroller init failed: %s\n", SDL_GetError());
        return;
    }

    SDL_GameControllerEventState(SDL_ENABLE);

    for (int i = 0; i < SDL_NumJoysticks(); i++)
    {
        SDL_GameController *gc;
        if (SDL_IsGameController(i) && (gc = SDL_GameControllerOpen(i)))
        {
            fprintf(stderr, "[controls] opened gamepad %d: %s\n",
                    i, SDL_GameControllerNameForIndex(i));
            ffb_attach(gc);
        }
    }
}

static void *input_thread_main(void *unused)
{
    (void)unused;

    fprintf(stderr, "[controls] input monitor started\n");

    while (input_thread_running)
    {
        if (!sdl_window)
        {
            usleep(10000);
            continue;
        }

        SDL_PumpEvents();

        SDL_Event event;

        while (SDL_PeepEvents(
                   &event,
                   1,
                   SDL_GETEVENT,
                   SDL_FIRSTEVENT,
                   SDL_LASTEVENT) > 0)
        {
            controls_handle_event(&event);
        }

        ffb_update();
        usleep(5000);
    }

    fprintf(stderr, "[controls] input monitor stopped\n");
    return NULL;
}

/* Exit at the render thread's next frame, falling back to exiting here if
 * it has stopped presenting. */
static void controls_exit(void)
{
    input_thread_running = 0;
    graphics_request_exit();
    for (int i = 0; i < 200; i++) usleep(10000);
    if (!graphics_claim_exit()) for (;;) pause();
    exit(0);
}

void controls_handle_event(const SDL_Event *event)
{
    if (!event)
    {
        return;
    }

    if (event->type == SDL_QUIT)
    {
        fprintf(stderr, "[controls] SDL_QUIT received\n");
        controls_exit();
    }

    if (event->type == SDL_WINDOWEVENT &&
        (event->window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
         event->window.event == SDL_WINDOWEVENT_RESIZED))
    {
        graphics_sync_window_size();
    }

    /* Alt+Enter: toggle borderless fullscreen. */
    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_RETURN &&
        (event->key.keysym.mod & KMOD_ALT) &&
        !event->key.repeat)
    {
        fprintf(stderr, "[controls] Alt+Enter -> toggle fullscreen\n");
        graphics_toggle_fullscreen();
        return;
    }

    /* Alt+F4: graceful exit - batocera maps its exit hotkey to this. exit(0)
     * runs the preload destructor, which stops the input thread and shuts
     * down sound and graphics cleanly. */
    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_F4 &&
        (event->key.keysym.mod & KMOD_ALT) &&
        !event->key.repeat)
    {
        fprintf(stderr, "[controls] Alt+F4 -> exit\n");
        controls_exit();
    }

    /* F12: save a screenshot of the next frame. */
    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_F12 &&
        !event->key.repeat)
    {
        screenshot_request();
        return;
    }

    /* -------- Game controller (batocera pad) -------- */
    if (event->type == SDL_CONTROLLERDEVICEADDED)
    {
        ffb_attach(SDL_GameControllerOpen(event->cdevice.which));
        return;
    }

    if (event->type == SDL_CONTROLLERDEVICEREMOVED)
    {
        ffb_detach(event->cdevice.which);
        return;
    }

    if (event->type == SDL_CONTROLLERAXISMOTION)
    {
        int v = event->caxis.value;
        switch (event->caxis.axis)
        {
        case SDL_CONTROLLER_AXIS_LEFTX:        virtual_steer_axis = v; break;
        case SDL_CONTROLLER_AXIS_TRIGGERRIGHT: virtual_accel_axis = (v > PAD_AXIS_DEADZONE) ? (v * 255 / 32767) : -1; break; /* R2 */
        case SDL_CONTROLLER_AXIS_TRIGGERLEFT:  virtual_brake_axis = (v > PAD_AXIS_DEADZONE) ? (v * 255 / 32767) : -1; break; /* L2 */
        default: break;
        }
        return;
    }

    if (event->type == SDL_CONTROLLERBUTTONDOWN ||
        event->type == SDL_CONTROLLERBUTTONUP)
    {
        static int pad_guide = 0, pad_l3 = 0, pad_r3 = 0;
        int d = (event->type == SDL_CONTROLLERBUTTONDOWN);
        switch (event->cbutton.button)
        {
        case SDL_CONTROLLER_BUTTON_BACK:          virtual_coin1 = d; break;  /* Select */
        case SDL_CONTROLLER_BUTTON_START:         virtual_start1 = d; break;
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:  virtual_gear_down = d; break; /* L1 */
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: virtual_gear_up = d; break;   /* R1 */
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:     virtual_steer_left = d; break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:    virtual_steer_right = d; break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP:       virtual_accel = d; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:     virtual_brake = d; break;
        case SDL_CONTROLLER_BUTTON_Y:             virtual_view = d; break;   /* north */
        case SDL_CONTROLLER_BUTTON_X:             virtual_siren = d; break;  /* west  */
        /* Guide + L3 = service, Guide + R3 = test */
        case SDL_CONTROLLER_BUTTON_GUIDE:      pad_guide = d; break;
        case SDL_CONTROLLER_BUTTON_LEFTSTICK:  pad_l3 = d; break;
        case SDL_CONTROLLER_BUTTON_RIGHTSTICK: pad_r3 = d; break;
        default: break;
        }
        virtual_service = (pad_guide && pad_l3);
        virtual_test_button = (pad_guide && pad_r3);
        return;
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_t &&
        !event->key.repeat)
    {
        virtual_test_button = 1;
        fprintf(stderr, "[controls] T -> TEST button held\n");
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_t)
    {
        virtual_test_button = 0;
        fprintf(stderr, "[controls] T -> TEST button released\n");
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_5 &&
        !event->key.repeat)
    {
        virtual_coin1 = 1;
        ringriders_coin_pulse(); /* Ring Riders counts coin-meter pulses */
        champrace_coin_pulse();  /* Championship Tuning Race likewise */
        fprintf(stderr, "[controls] 5 -> COIN1 held\n");
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_5)
    {
        virtual_coin1 = 0;
        fprintf(stderr, "[controls] 5 -> COIN1 released\n");
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_1 &&
        !event->key.repeat)
    {
        virtual_start1 = 1;
        fprintf(stderr, "[controls] 1 -> START held\n");
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_1)
    {
        virtual_start1 = 0;
        fprintf(stderr, "[controls] 1 -> START released\n");
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_9 &&
        !event->key.repeat)
    {
        virtual_service = 1;
        fprintf(stderr, "[controls] 9 -> SERVICE held\n");
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_9)
    {
        virtual_service = 0;
        fprintf(stderr, "[controls] 9 -> SERVICE released\n");
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_EQUALS &&
        !event->key.repeat)
    {
        virtual_volume_up = 1;
        fprintf(stderr, "[controls] = -> VOLUME UP held\n");
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_EQUALS)
    {
        virtual_volume_up = 0;
        fprintf(stderr, "[controls] = -> VOLUME UP released\n");
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_MINUS &&
        !event->key.repeat)
    {
        virtual_volume_down = 1;
        fprintf(stderr, "[controls] - -> VOLUME DOWN held\n");
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_MINUS)
    {
        virtual_volume_down = 0;
        fprintf(stderr, "[controls] - -> VOLUME DOWN released\n");
    }

    /* View and Siren double as test-menu up/down navigation - no separate nav switch exists. */
    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_v &&
        !event->key.repeat)
    {
        virtual_view = 1;
        fprintf(stderr, "[controls] V -> VIEW held\n");
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_v)
    {
        virtual_view = 0;
        fprintf(stderr, "[controls] V -> VIEW released\n");
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_s &&
        !event->key.repeat)
    {
        virtual_siren = 1;
        fprintf(stderr, "[controls] S -> SIREN held\n");
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_s)
    {
        virtual_siren = 0;
        fprintf(stderr, "[controls] S -> SIREN released\n");
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_e &&
        !event->key.repeat)
    {
        virtual_estop ^= 1;
        fprintf(stderr, "[controls] E -> motion E-STOP %s\n",
                virtual_estop ? "PRESSED (platform disabled)" : "released (platform armed)");
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_LEFT)
    {
        virtual_steer_left = 1;
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_LEFT)
    {
        virtual_steer_left = 0;
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_RIGHT)
    {
        virtual_steer_right = 1;
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_RIGHT)
    {
        virtual_steer_right = 0;
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_UP)
    {
        virtual_accel = 1;
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_UP)
    {
        virtual_accel = 0;
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_DOWN)
    {
        virtual_brake = 1;
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_DOWN)
    {
        virtual_brake = 0;
    }

    /* Championship Tuning Race manual gearbox: Z = down, X = up. */
    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_z &&
        !event->key.repeat)
    {
        virtual_gear_down = 1;
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_z)
    {
        virtual_gear_down = 0;
    }

    if (event->type == SDL_KEYDOWN &&
        event->key.keysym.sym == SDLK_x &&
        !event->key.repeat)
    {
        virtual_gear_up = 1;
    }

    if (event->type == SDL_KEYUP &&
        event->key.keysym.sym == SDLK_x)
    {
        virtual_gear_up = 0;
    }
}

void controls_start_input_thread(void)
{
    if (input_thread_running)
    {
        return;
    }

    if (!sdl_window)
    {
        return;
    }

    input_thread_running = 1;

    controls_open_gamepads();

    if (pthread_create(&input_thread, NULL, input_thread_main, NULL) != 0)
    {
        input_thread_running = 0;
        fprintf(stderr, "[controls] failed to create input thread\n");
        return;
    }

    pthread_detach(input_thread);
}

void controls_stop_input_thread(void)
{
    input_thread_running = 0;
}

void controls_reset_input_state(void)
{
    virtual_test_button = 0;
    virtual_coin1 = 0;
    virtual_start1 = 0;
    virtual_service = 0;
    virtual_view = 0;
    virtual_siren = 0;
    virtual_volume_up = 0;
    virtual_volume_down = 0;
    virtual_estop = 1; /* pressed in / platform disabled, matching startup default */
    virtual_steer_left = 0;
    virtual_steer_right = 0;
    virtual_accel = 0;
    virtual_brake = 0;
    virtual_gear_up = 0;
    virtual_gear_down = 0;
}

