#include <stdlib.h>
#include <string.h>
#include "../live/scene.h"
#include "../live/random.h"

const char title[] = "LCB / Shortest path";
const uint32_t palette[] = {
    0x081124, 0x27354e, 0x135569, 0x126776, 0x0b8189, 0x10a89d,
    0x2ed4b8, 0x86fcd2, 0xe1fff4, 0xffb64e, 0xfff2b0, 0xf46958
};

enum { W = 47, H = 25, N = W * H, SIDE = 6, START = (H - 2) * W + 1 };
extern int flood(int *grid, int *queue, int width, int start);

static const int direction[] = {-W, 1, W, -1};
static int grid[N], path[N], length, tick, farthest;
static int center_x(int i) { return (WIDTH - W * SIDE) / 2 + i % W * SIDE + SIDE / 2; }
static int center_y(int i) { return (HEIGHT - H * SIDE) / 2 + i / W * SIDE + SIDE / 2; }

static int choose(int count) {
    int shift = 32, value;
    for (int n = count; n; n >>= 1) shift--;
    do {
        value = (int)(word() >> shift);
    } while (value >= count);
    return value;
}

/* Follow the distance gradient back to the starting cell. */
static void trace(int goal) {
    length = tick = 0;
    path[length++] = goal;
    while (goal != START) {
        for (int k = 0; k < 4; k++) {
            int next = goal + direction[k];
            if (grid[next] != grid[goal] - 1) continue;
            path[length++] = next;
            goal = next;
            break;
        }
    }
}

void reset(void) {
    /* Carve the odd cells, using the same scratch array for DFS and BFS. */
    int work[N], depth = 1;
    seed(53);
    for (int i = 0; i < N; i++) grid[i] = -1;
    work[0] = START;
    grid[START] = 0;
    while (depth) {
        int i = work[depth - 1], choices[4], count = 0;
        for (int k = 0; k < 4; k++) {
            int dest = i + 2 * direction[k];
            if ((unsigned)dest < N && dest % W > 0 && dest % W < W - 1 && grid[dest] < 0)
                choices[count++] = direction[k];
        }
        if (!count) {
            depth--;
            continue;
        }
        int d = choices[choose(count)];
        grid[i + d] = grid[i + 2*d] = 0;
        work[depth++] = i + 2*d;
    }
    for (int i = 0; i < 34; i++) {
        int x = 1 + choose(W - 2);
        int y = 1 + choose(H - 2);
        if ((x + y) % 2) grid[y*W + x] = 0;
    }
    farthest = flood(grid, work, W, START);
    trace(2*W - 2);
}

static void marker(Canvas image, int cell, int color) {
    for (int dy = -4; dy <= 4; dy++) {
        int radius = abs(dy) <= 2 ? 4 : 6 - abs(dy);
        memset(&image[center_y(cell) + dy][center_x(cell) - radius], color, 2*radius + 1);
    }
}

void advance(Canvas image, int x, int y) {
    if (x >= 0) {
        int nearest = WIDTH*WIDTH + HEIGHT*HEIGHT, goal = START;
        for (int i = 0; i < N; i++) {
            if (grid[i] <= 0) continue;
            int dx = center_x(i) - x, dy = center_y(i) - y;
            int distance = dx*dx + dy*dy;
            if (distance < nearest) {
                nearest = distance;
                goal = i;
            }
        }
        if (goal != path[0]) trace(goal);
    }
    uint8_t cells[N];
    int wave = (farthest + 12) * (tick < 36 ? tick + 8 : 44) / 44;
    for (int i = 0; i < N; i++) {
        int age = wave - grid[i];
        cells[i] = grid[i] < 0 ? 0 : age < 0 ? 1 : age >= 12 ? 2 : (uint8_t)(8 - age / 2);
    }
    for (int i = 0; i < length && i < (tick - 36) * length / 31; i++) cells[path[i]] = 9;
    for (int i = 0; i < N; i++)
        for (int dy = -SIDE/2; dy < SIDE/2; dy++)
            memset(&image[center_y(i) + dy][center_x(i) - SIDE/2], cells[i], SIDE);
    marker(image, START, 10);
    marker(image, path[0], 11);
    tick = (tick + 1) % FRAMES;
}
