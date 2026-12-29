extern int host_value;
extern int host_read(int increment);
extern int check_elf(void);

static volatile int offsets[] = {-4, 8, 1};

int main(void) {
    if (check_elf()) return 1;
    if (host_value != 71) return 2;
    return host_read(offsets[host_value / 64]) != 88;
}
