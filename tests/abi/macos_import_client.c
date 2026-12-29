extern int values[];
extern int add_value(int value);
extern __attribute__((weak_import)) int optional_value(void);

static int *volatile element = values + 1;
static int (*volatile function)(int) = add_value;

int main(void) {
    if (add_value(5) != 28 || add_value(7) != 30) return 1;
    if (values[0] != 7 || element != values + 1 || *element != 11) return 2;
    if (function != add_value || function(values[2]) != 36) return 3;
    if (!optional_value || optional_value() != 17) return 4;
    return 0;
}
