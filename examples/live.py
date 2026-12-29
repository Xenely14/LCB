"""Live LCB examples. The native kernels mutate host-owned arrays in place."""
import ctypes as c
from math import cos, pi, sin
import os
from random import Random
import subprocess

WIDTH, HEIGHT = 288, 162
FRAMES = 84


def palette(hex_colors):
    return [bytes.fromhex(color) for color in hex_colors.split()]


def carve(w, h, start):
    # Carve a connected maze, then open a few shortcuts to give the search choices.
    rng = Random(53)
    grid = [-1] * (w*h)
    unvisited = {y*w + x for y in range(1, h, 2) for x in range(1, w, 2)}
    unvisited.remove(start)
    stack = [start]
    grid[start] = 0
    while stack:
        i = stack[-1]
        choices = [d for d in (-w, 1, w, -1) if i + 2*d in unvisited]
        if choices:
            d = rng.choice(choices)
            grid[i + d] = grid[i + 2*d] = 0
            unvisited.remove(i + 2*d)
            stack.append(i + 2*d)
        else:
            stack.pop()
    for _ in range(34):
        x, y = rng.randrange(1, w - 1), rng.randrange(1, h - 1)
        if (x + y) % 2:
            grid[y*w + x] = 0
    return (c.c_int32 * (w*h))(*grid)


def maze(lib):
    w, h = 47, 25
    start, goal = (h - 2)*w + 1, 2*w - 2
    grid = carve(w, h, start)
    queue = (c.c_int32 * (w*h))()
    steps = (-w, 1, w, -1)
    flood = lib.flood
    flood.argtypes = [c.POINTER(c.c_int32)] * 2 + [c.c_int32] * 2
    flood.restype = c.c_int32
    farthest = flood(grid, queue, w, start)
    colors = palette("081124 27354e 135569 126776 0b8189 10a89d 2ed4b8 86fcd2 e1fff4 ffb64e fff2b0 f46958")
    side = 6
    left, top = (WIDTH - w*side) // 2, (HEIGHT - h*side) // 2
    tiles = [bytes([index]) * side for index in range(len(colors))]

    def center(i):
        return left + (i % w)*side + side//2, top + (i // w)*side + side//2

    positions = {i: center(i) for i, d in enumerate(grid) if d > 0}
    tick, last, cursor = 0, None, None
    while True:
        if goal != last:
            # Walk back to the source through decreasing distances.
            path = [goal]
            while path[-1] != start:
                i = path[-1]
                path.append(next(i + d for d in steps if grid[i + d] == grid[i] - 1))
            tick, last = 0, goal
        wave = (farthest + 12) * min(44, tick + 8) // 44
        cells = [0 if d < 0 else 1 if d > wave else max(2, 8 - (wave - d)//2) for d in grid]
        for i in path[:max(0, tick - 36) * len(path)//31]:
            cells[i] = 9
        frame = bytearray(WIDTH * HEIGHT)
        for y in range(h):
            row = b"".join(tiles[i] for i in cells[y*w:(y+1)*w])
            for line in range(side):
                offset = (top + y*side + line)*WIDTH + left
                frame[offset:offset + len(row)] = row
        for index, color in [(start, 10), (goal, 11)]:
            x, y = positions[index]
            for dy in range(-4, 5):
                edge = (y + dy)*WIDTH + x
                size = min(4, 6 - abs(dy))
                frame[edge - size:edge + size + 1] = bytes([color]) * (2*size + 1)
        point = yield b"".join(map(colors.__getitem__, frame))
        tick = (tick + 1) % FRAMES
        if point and point != cursor:
            cursor = point
            x, y = point
            goal = min(positions, key=lambda i: (positions[i][0] - x)**2 + (positions[i][1] - y)**2)


def sand(lib):
    w, h = WIDTH // 2, HEIGHT // 2
    pixels = bytearray(w * h)
    grid = (c.c_uint8 * len(pixels)).from_buffer(pixels)
    pixels[:w] = pixels[-w:] = bytes([1]) * w
    for y in range(h):
        pixels[y*w] = pixels[(y + 1)*w - 1] = 1
    for x, y, radius in [(30, 18, 9), (72, 13, 9), (113, 18, 9),
                         (50, 36, 8), (93, 36, 8), (72, 50, 8)]:
        for dx in range(-radius, radius + 1):
            i = (y + abs(dx)//2)*w + x + dx
            pixels[i] = pixels[i+w] = 1
    step = lib.step
    step.argtypes = [c.POINTER(c.c_uint8), c.c_size_t, c.c_size_t, c.c_uint32]
    step.restype = None
    colors = [color * 2 for color in palette(
        "10142c 7587ac ffe281 ffad49 ff7538 f64954 e63779 ba3e93 943ab4 6f60dd")]
    tick, point = 0, None
    while True:
        for _ in range(4):
            offset = round(8 * sin(tick * 0.045))
            streams = [(30 + offset, 2), (72 - offset, 2), (113 + offset, 2)]
            if point:
                streams = [(point[0]//2, point[1]//2)]
            for j, (x, y) in enumerate(streams):
                for dx in range(-2, 3):
                    if 0 < x + dx < w - 1 and 0 < y < h - 1:
                        i = y*w + x + dx
                        if not pixels[i]:
                            pixels[i] = 2 + (tick//39 + 2*j) % 8
            step(grid, w, h, tick)
            tick += 1
        # Let the first grains reach the floor before showing the window.
        if tick >= 132:
            point = yield b"".join(b"".join(map(colors.__getitem__, pixels[i:i+w]))*2
                                   for i in range(0, len(pixels), w))


def vortex(lib):
    rng = Random(12)
    count = 1100
    points = (c.c_double * (2 * count))()
    for i in range(count):
        radius = rng.uniform(6, 74)
        angle = pi * (i//2 % 2) + 0.049 * radius + rng.gauss(0, 0.34)
        points[2*i] = (88 if i % 2 else 200) + radius*cos(angle)
        points[2*i + 1] = 81 + radius*sin(angle)
    step = lib.step
    step.argtypes = [c.POINTER(c.c_double), c.c_size_t, c.c_double, c.c_double, c.c_double]
    step.restype = None
    colors = palette("080e20 0a213c 0d3453 104768 0e6081 0d7b93 0ea7ac 23cac2 5be9d2 94ffe4 e6fffc "
                     "26162b 46203c 702845 9c3546 c94b46 e96547 ff9556 ffc677 ffe4a9 fff8d8")
    fade = bytes(0 if i in (0, 1, 11) else i - 1 for i in range(256))
    frame = bytearray(WIDTH * HEIGHT)
    tick, point = 0, None
    while True:
        cx, cy = point or (88 + 6*sin(tick*0.08), 81 + 14*sin(tick*0.06))
        # Two offset rotations mix the clouds. Preserve a fading history of their positions.
        frame = frame.translate(fade)
        for sub in range(3):
            step(points, count, cx, cy, 27.0)
            step(points, count, WIDTH - cx, HEIGHT - cy, 27.0)
            for i in range(count):
                x, y = int(points[2*i]), int(points[2*i + 1])
                if 0 <= x < WIDTH and 0 <= y < HEIGHT:
                    frame[y*WIDTH + x] = (10 if i % 2 else 20) - 2 + sub
        tick += 1
        if tick >= 10:
            point = yield b"".join(map(colors.__getitem__, frame))


SCENES = {"maze": ("flood.ir", maze), "sand": ("step.ir", sand), "vortex": ("step.ir", vortex)}


def record(scene, output):
    # Encode the same sequence of RGB buffers that the window displays.
    cmd = [os.environ.get("FFMPEG", "ffmpeg"), "-loglevel", "error", "-y",
           "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{WIDTH}x{HEIGHT}", "-r", "16",
           "-i", "-", "-filter_complex", "split[a][b];[a]palettegen[p];[b][p]paletteuse=dither=none",
           "-loop", "0", str(output)]
    try:
        subprocess.run(cmd, input=b"".join(next(scene) for _ in range(FRAMES)), check=True)
    except FileNotFoundError:
        raise SystemExit("Install FFmpeg or set FFMPEG to its executable path to use --gif.")
    print(output)


def play(name, module, output):
    lib = c.CDLL(str(module))
    _, simulate = SCENES[name]
    if output:
        record(simulate(lib), output)
        return
    try:
        import tkinter as tk
    except ImportError:
        raise SystemExit("Install Tk for your Python or use --gif to record without a window.")
    try:
        window = tk.Tk()
    except tk.TclError as error:
        raise SystemExit(f"Use Python with Tk, or add --gif for headless rendering. {error}")
    window.resizable(False, False)
    window.title(f"LCB · {name}    |    Drag to interact    Space to pause    R to reset")
    screen = tk.Label(window, borderwidth=0)
    screen.pack()
    scale = 3
    scene, point, timer = None, None, None
    paused = False
    header = f"P6\n{WIDTH} {HEIGHT}\n255\n".encode()

    def move(event):
        nonlocal point
        point = event.x // scale, event.y // scale

    def release(event):
        nonlocal point
        point = None

    def close():
        window.after_cancel(timer)
        window.destroy()

    def key(event):
        nonlocal scene, paused
        if event.keysym == "space":
            paused = not paused
        elif event.keysym.lower() == "r":
            scene, paused = None, False
            release(event)
        elif event.keysym == "Escape":
            close()

    def redraw():
        nonlocal scene, timer
        if not paused:
            if scene is None:
                scene = simulate(lib)
                frame = next(scene)
            else:
                frame = scene.send(point)
            screen.image = tk.PhotoImage(data=header + frame, format="PPM").zoom(scale)
            screen.configure(image=screen.image)
        timer = window.after(50, redraw)

    screen.bind("<Button-1>", move)
    screen.bind("<B1-Motion>", move)
    if name != "maze":
        screen.bind("<ButtonRelease-1>", release)
    window.protocol("WM_DELETE_WINDOW", close)
    window.bind("<Key>", key)
    redraw()
    window.mainloop()
