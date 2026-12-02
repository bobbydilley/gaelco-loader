#ifndef SCREENSHOT_H
#define SCREENSHOT_H

/* Ask for a screenshot of the next presented frame (F12). */
void screenshot_request(void);

/* At swap, after the frame is drawn into the window: if one was asked for,
 * read the given window rectangle and save it as a PNG. */
void screenshot_capture(int x, int y, int w, int h);

#endif
