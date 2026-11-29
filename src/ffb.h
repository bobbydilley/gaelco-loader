#ifndef FFB_H
#define FFB_H

#include <SDL2/SDL.h>

/*
 * Force feedback from the cabinets' motors: the steering-wheel motor (Tokyo
 * Cop, Championship Tuning Race) or handlebar motion motor (Ring Riders) and
 * Ring Riders' handlebar vibrator. A wheel with force feedback gets the motor
 * as a constant force; any other controller rumbles.
 */

/* Signed motor force, -1 (push left) .. 1 (push right). */
void ffb_set_motor(float force);
/* Vibration, 0 .. 1. */
void ffb_set_vibration(float level);

void ffb_attach(SDL_GameController *gc);
void ffb_detach(SDL_JoystickID id);
/* Push the current state to the controllers; call regularly. */
void ffb_update(void);

#endif
