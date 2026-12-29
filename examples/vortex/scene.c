#include <math.h>
#include "../live/scene.h"
#include "../live/random.h"

const char title[] = "LCB / Particle vortices";
const uint32_t palette[] = {
    0x080e20, 0x0a213c, 0x0d3453, 0x104768, 0x0e6081, 0x0d7b93, 0x0ea7ac,
    0x23cac2, 0x5be9d2, 0x94ffe4, 0xe6fffc, 0x26162b, 0x46203c, 0x702845,
    0x9c3546, 0xc94b46, 0xe96547, 0xff9556, 0xffc677, 0xffe4a9, 0xfff8d8
};

enum { COUNT = 1100 };
typedef struct { double x, y; } Point;
extern void step(Point *points, size_t count, double cx, double cy, double strength);

static Point points[COUNT];
static unsigned tick;

static double uniform(void) {
    uint32_t hi = word() >> 5;
    uint32_t lo = word() >> 6;
    return (hi * 67108864.0 + lo) / 9007199254740992.0;
}

void reset(void) {
    const double pi = 3.141592653589793;
    seed(12);
    tick = 0;
    double spare = 0;
    for (int i = 0; i < COUNT; i++) {
        double radius = 6 + 68 * uniform();
        double noise = spare;
        if (i % 2 == 0) {
            /* Box-Muller supplies a pair of angular offsets. */
            double angle = 2 * pi * uniform();
            double scale = sqrt(-2 * log(1 - uniform()));
            noise = cos(angle) * scale;
            spare = sin(angle) * scale;
        }
        double angle = pi * (i / 2 % 2) + 0.049 * radius + 0.34 * noise;
        points[i].x = (i % 2 ? 88 : 200) + radius * cos(angle);
        points[i].y = 81 + radius * sin(angle);
    }
}

void advance(Canvas image, int x, int y) {
    do {
        double cx = x < 0 ? 88 + 6 * sin(tick * 0.08) : x;
        double cy = x < 0 ? 81 + 14 * sin(tick * 0.06) : y;
        for (int row = 0; row < HEIGHT; row++)
            for (int col = 0; col < WIDTH; col++) {
                int color = image[row][col];
                image[row][col] = color == 0 || color == 11 ? 0 : (uint8_t)(color - 1);
            }
        for (int sub = 0; sub < 3; sub++) {
            step(points, COUNT, cx, cy, 27);
            step(points, COUNT, WIDTH - cx, HEIGHT - cy, 27);
            for (int i = 0; i < COUNT; i++) {
                int px = (int)points[i].x, py = (int)points[i].y;
                if ((unsigned)px < WIDTH && (unsigned)py < HEIGHT)
                    image[py][px] = (uint8_t)((i % 2 ? 8 : 18) + sub);
            }
        }
    } while (++tick < 10); /* Fill the trails before the first frame. */
}
