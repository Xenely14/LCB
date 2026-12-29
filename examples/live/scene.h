/* Every program links one scene and its LCB object with the same window. */
#ifndef SCENE_H
#define SCENE_H

#include <stdint.h>
#include <stddef.h>

enum { WIDTH = 288, HEIGHT = 162, FRAMES = 84, SCALE = 3 };
typedef uint8_t Canvas[HEIGHT][WIDTH];

extern const char title[];
extern const uint32_t palette[]; /* 0xRRGGBB */
void reset(void);
void advance(Canvas image, int x, int y); /* x < 0 when the pointer is up */

#endif
