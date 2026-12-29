#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../live/scene.h"

const char title[] = "LCB / Falling sand";
const uint32_t palette[] = {
    0x10142c, 0x7587ac, 0xffe281, 0xffad49, 0xff7538,
    0xf64954, 0xe63779, 0xba3e93, 0x943ab4, 0x6f60dd
};

enum { W = WIDTH / 2, H = HEIGHT / 2 };
extern void step(void *grid, size_t width, size_t height, uint32_t seed);

static uint8_t grid[H][W];
static uint32_t tick;

void reset(void) {
    static const struct { int x, y, radius; } rocks[] = {
        {30, 18, 9}, {72, 13, 9}, {113, 18, 9}, {50, 36, 8}, {93, 36, 8}, {72, 50, 8}
    };
    tick = 0;
    memset(grid, 0, sizeof grid);
    memset(grid[0], 1, W);
    memset(grid[H - 1], 1, W);
    for (int y = 0; y < H; y++) grid[y][0] = grid[y][W - 1] = 1;
    for (size_t i = 0; i < sizeof rocks / sizeof *rocks; i++) {
        for (int dx = -rocks[i].radius; dx <= rocks[i].radius; dx++) {
            int x = rocks[i].x + dx, y = rocks[i].y + abs(dx) / 2;
            grid[y][x] = grid[y + 1][x] = 1;
        }
    }
}

static void pour(int x, int y, int stream) {
    if (y <= 0 || y >= H - 1) return;
    for (int i = x - 2; i <= x + 2; i++)
        if (i > 0 && i < W - 1 && !grid[y][i])
            grid[y][i] = (uint8_t)(2 + (tick / 39 + 2 * stream) % 8);
}

void advance(Canvas image, int x, int y) {
    /* Pre-roll once so the first grains have reached the floor. */
    unsigned steps = tick ? 4 : 132;
    for (unsigned i = 0; i < steps; i++, tick++) {
        if (x >= 0) {
            pour(x / 2, y / 2, 0);
        } else {
            int offset = (int)round(8 * sin(tick * 0.045));
            pour(30 + offset, 2, 0);
            pour(72 - offset, 2, 1);
            pour(113 + offset, 2, 2);
        }
        step(grid, W, H, tick);
    }
    for (int row = 0; row < HEIGHT; row++)
        for (int col = 0; col < WIDTH; col++)
            image[row][col] = grid[row / 2][col / 2];
}
