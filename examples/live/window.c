/* Compile once and link with any of the scene.c + IR pairs. */
#define GL_SILENCE_DEPRECATION
#include <GLFW/glfw3.h>
#include <stdio.h>
#include <string.h>
#include "scene.h"

enum { WIN_W = WIDTH * SCALE, WIN_H = HEIGHT * SCALE };
static Canvas image;
static uint8_t rgb[HEIGHT][WIDTH][3];
static int mouse_x = -1, mouse_y, pressed, pending, paused, restart;

static void start(void) {
    memset(image, 0, sizeof image);
    pending = paused = restart = 0;
    mouse_x = -1;
    reset();
}

static void frame(void) {
    advance(image, mouse_x, mouse_y);
    pending = 0;
    if (!pressed) mouse_x = -1;
    for (int y = 0; y < HEIGHT; y++)
        for (int x = 0; x < WIDTH; x++) {
            uint32_t color = palette[image[y][x]];
            rgb[y][x][0] = (uint8_t)(color >> 16);
            rgb[y][x][1] = (uint8_t)(color >> 8);
            rgb[y][x][2] = (uint8_t)color;
        }
}

static int dump(const char *path) {
    FILE *file = fopen(path, "wb");
    if (!file) return 1;
    start();
    for (int i = 0; i < FRAMES; i++) {
        frame();
        if (fwrite(rgb, sizeof rgb, 1, file) != 1) {
            fclose(file);
            return 1;
        }
    }
    return fclose(file) != 0;
}

static void keyboard(GLFWwindow *window, int key, int scan, int action, int mods) {
    (void)scan;
    (void)mods;
    if (action != GLFW_PRESS) return;
    if (key == GLFW_KEY_ESCAPE) glfwSetWindowShouldClose(window, 1);
    if (key == GLFW_KEY_SPACE) paused = !paused;
    if (key == GLFW_KEY_R) restart = 1;
}

static void pointer(GLFWwindow *window, double x, double y) {
    (void)window;
    if (!pressed) return;
    if (x < 0 || y < 0 || x >= WIN_W || y >= WIN_H) return;
    pending = 1;
    mouse_x = (int)x / SCALE;
    mouse_y = (int)y / SCALE;
}

static void button(GLFWwindow *window, int which, int action, int mods) {
    (void)mods;
    if (which != GLFW_MOUSE_BUTTON_LEFT) return;
    pressed = action == GLFW_PRESS;
    if (!pressed) {
        /* Do not lose a click that starts and ends between two frames. */
        if (!pending) mouse_x = -1;
    } else {
        double x, y;
        glfwGetCursorPos(window, &x, &y);
        pointer(window, x, y);
    }
}

/* The first row in the texture is the top row of the simulation. */
static void draw(void) {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, WIDTH, HEIGHT, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    glBegin(GL_TRIANGLE_STRIP);
    glTexCoord2i(0, 0); glVertex2i(-1,  1);
    glTexCoord2i(0, 1); glVertex2i(-1, -1);
    glTexCoord2i(1, 0); glVertex2i( 1,  1);
    glTexCoord2i(1, 1); glVertex2i( 1, -1);
    glEnd();
}

/* Check every pixel of the scaled back buffer before swapping. */
static int check(int index) {
    static uint8_t pixels[WIN_H][WIN_W][3];
    glReadPixels(0, 0, WIN_W, WIN_H, GL_RGB, GL_UNSIGNED_BYTE, pixels);
    if (glGetError() != GL_NO_ERROR) return 0;
    for (int y = 0; y < WIN_H; y++)
        for (int x = 0; x < WIN_W; x++)
            if (memcmp(pixels[WIN_H - 1 - y][x], rgb[y / SCALE][x / SCALE], 3)) {
                fprintf(stderr, "Frame %d differs at %d,%d\n", index, x, y);
                return 0;
            }
    return 1;
}

static int run(GLFWwindow *window, int verify) {
    int width, height;
    glfwGetFramebufferSize(window, &width, &height);
    if (verify && (width != WIN_W || height != WIN_H)) return 1;
    glfwSetKeyCallback(window, keyboard);
    glfwSetCursorPosCallback(window, pointer);
    glfwSetMouseButtonCallback(window, button);
    glfwMakeContextCurrent(window);
    glfwSwapInterval(0);
    glViewport(0, 0, width, height);
    glDisable(GL_DITHER);
    glEnable(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, WIDTH, HEIGHT, 0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
    if (glGetError() != GL_NO_ERROR) return 1;
    start();
    double next = 0;
    int index = 0;
    while (!glfwWindowShouldClose(window)) {
        double wait = next - glfwGetTime();
        if (!verify && !restart && wait > 0) {
            glfwWaitEventsTimeout(wait);
            continue;
        }
        next = glfwGetTime() + 0.05;
        if (restart) start();
        if (!paused) frame();
        draw();
        if (verify) {
            if (!check(index)) return 1;
            if (++index == FRAMES) {
                printf("%s, %s, %d frames verified at %dx%d\n", title,
                       (const char *)glGetString(GL_RENDERER), index, width, height);
                return 0;
            }
        }
        glfwSwapBuffers(window);
        if (paused) glfwWaitEvents();
        else glfwPollEvents();
    }
    return verify;
}

static void error(int code, const char *description) {
    fprintf(stderr, "GLFW error %d: %s\n", code, description);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--frames")) return dump(argv[2]);
    int verify = argc == 2 && !strcmp(argv[1], "--check");
    if (argc != 1 && !verify) {
        fprintf(stderr, "usage: %s [--check | --frames FILE]\n", argv[0]);
        return 2;
    }
    glfwSetErrorCallback(error);
    if (!glfwInit()) return 1;
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 1);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    glfwWindowHint(GLFW_VISIBLE, !verify);
#ifdef __APPLE__
    glfwWindowHint(GLFW_COCOA_RETINA_FRAMEBUFFER, GLFW_FALSE);
#endif
    char caption[128];
    snprintf(caption, sizeof caption, "%s    |    Drag to interact    Space to pause    R to reset", title);
    GLFWwindow *window = glfwCreateWindow(WIN_W, WIN_H, caption, NULL, NULL);
    int status = window ? run(window, verify) : 1;
    glfwTerminate();
    return status;
}
