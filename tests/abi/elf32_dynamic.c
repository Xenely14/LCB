#ifdef ELF32_PROVIDER
int shared_value = 7;

int shared_add(int value) {
    return value + shared_value;
}
#else
extern int shared_value;
extern int shared_add(int value);

static int local_value = 11;
int *local_pointer = &local_value;
int *shared_pointer = &shared_value;
int (*shared_function)(int) = shared_add;

int combined_result(int value) {
    return shared_add(value) + shared_function(2) + *local_pointer + *shared_pointer + shared_value;
}
#endif
