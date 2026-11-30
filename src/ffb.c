#include "ffb.h"

#include <math.h>
#include <stdio.h>

#include "config.h"

#define FFB_MAX 8

typedef struct
{
    SDL_GameController *gc;
    SDL_JoystickID id;
    SDL_Haptic *haptic;
    int effect;             /* constant-force effect, or -1 to rumble */
    Sint16 level;
    Uint16 low, high;
    Uint32 rumbled;
} ffb_dev;

static ffb_dev devs[FFB_MAX];
static volatile float motor_force, vibration;

void ffb_set_motor(float force)
{
    motor_force = force < -1.0f ? -1.0f : force > 1.0f ? 1.0f : force;
}

void ffb_set_vibration(float level)
{
    vibration = level < 0.0f ? 0.0f : level > 1.0f ? 1.0f : level;
}

static float ffb_strength(void)
{
    int pct = config_get()->force_feedback;
    return pct <= 0 ? 0.0f : pct >= 100 ? 1.0f : pct / 100.0f;
}

void ffb_attach(SDL_GameController *gc)
{
    if (!gc || ffb_strength() <= 0.0f) return;
    SDL_JoystickID id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gc));
    ffb_dev *d = NULL;
    for (int i = 0; i < FFB_MAX; i++)
    {
        if (devs[i].gc && devs[i].id == id) return;
        if (!devs[i].gc && !d) d = &devs[i];
    }
    if (!d) return;
    *d = (ffb_dev){ gc, id, NULL, -1, 0, 0, 0, 0 };

    if (SDL_WasInit(SDL_INIT_HAPTIC) || SDL_InitSubSystem(SDL_INIT_HAPTIC) == 0)
        d->haptic = SDL_HapticOpenFromJoystick(SDL_GameControllerGetJoystick(gc));
    if (d->haptic && (SDL_HapticQuery(d->haptic) & SDL_HAPTIC_CONSTANT))
    {
        SDL_HapticEffect e;
        SDL_memset(&e, 0, sizeof e);
        e.type = SDL_HAPTIC_CONSTANT;
        e.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
        e.constant.direction.dir[0] = 1;
        e.constant.length = SDL_HAPTIC_INFINITY;
        d->effect = SDL_HapticNewEffect(d->haptic, &e);
        if (d->effect >= 0) SDL_HapticRunEffect(d->haptic, d->effect, 1);
    }
    if (d->effect < 0 && d->haptic) { SDL_HapticClose(d->haptic); d->haptic = NULL; }
    fprintf(stderr, "[ffb] %s: %s\n", SDL_GameControllerName(gc),
            d->effect >= 0 ? "force feedback" : SDL_GameControllerHasRumble(gc) ? "rumble" : "none");
}

void ffb_detach(SDL_JoystickID id)
{
    for (int i = 0; i < FFB_MAX; i++)
    {
        if (!devs[i].gc || devs[i].id != id) continue;
        if (devs[i].haptic) SDL_HapticClose(devs[i].haptic);
        devs[i].gc = NULL;
    }
}

void ffb_update(void)
{
    float s = ffb_strength(), f = motor_force * s, v = vibration * s;
    Uint32 now = SDL_GetTicks();
    for (int i = 0; i < FFB_MAX; i++)
    {
        ffb_dev *d = &devs[i];
        if (!d->gc) continue;
        if (d->effect >= 0)
        {
            Sint16 level = (Sint16)lroundf(f * 32767.0f);
            if (level == d->level) continue;
            SDL_HapticEffect e;
            SDL_memset(&e, 0, sizeof e);
            e.type = SDL_HAPTIC_CONSTANT;
            e.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
            e.constant.direction.dir[0] = 1;
            e.constant.length = SDL_HAPTIC_INFINITY;
            e.constant.level = level;
            if (SDL_HapticUpdateEffect(d->haptic, d->effect, &e) == 0) d->level = level;
            continue;
        }
        /* Rumble lasts 100 ms per call: refresh it while it is on. */
        Uint16 low = (Uint16)lroundf(fabsf(f) * 0xFFFF), high = (Uint16)lroundf(v * 0xFFFF);
        if (low == d->low && high == d->high && (!(low | high) || now - d->rumbled < 50)) continue;
        if (SDL_GameControllerRumble(d->gc, low, high, 100) == 0)
        {
            d->low = low;
            d->high = high;
            d->rumbled = now;
        }
    }
}
