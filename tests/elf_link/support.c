int host_value = 71;
int host_common;

int host_read(int increment) {
    return host_value + host_common + increment;
}

int (*host_callback)(int) = host_read;
