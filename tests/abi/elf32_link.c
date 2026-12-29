extern int from_ir;

int values[] = {5, 7, 9};
int *external_pointer = values + 1;
int zero_slot;

int from_c(int value) {
    return value + from_ir + zero_slot + *external_pointer;
}
