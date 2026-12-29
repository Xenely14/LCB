#define THISCALL __attribute__((thiscall))

typedef unsigned _BitInt(96) wide;
typedef struct { unsigned first, middle, last; } Record;
typedef wide (THISCALL *WideCall)(unsigned, unsigned);
typedef struct __attribute__((aligned(16))) { int value; } Aligned;
typedef struct { double value[1]; } Double;
typedef struct { float value; } Single;
typedef struct { unsigned char bytes[3], tag; } Tagged;

extern wide THISCALL ir_wide(unsigned, unsigned);
extern Record THISCALL ir_record(unsigned, unsigned);
extern int ir_checks(void);
extern Single ir_single(Aligned);
extern Tagged ir_tagged(Tagged);

Double c_double(Aligned input) {
    return (Double){{input.value + 0.25}};
}

Tagged c_tagged(Tagged input) {
    input.bytes[2] += input.tag;
    return input;
}

static wide wide_value(unsigned first, unsigned last) {
    return ((wide)first << 64) | ((wide)0xabcdef24u << 32) | last;
}

wide THISCALL c_wide(unsigned first, unsigned last) {
    return wide_value(first, last);
}

Record THISCALL c_record(unsigned first, unsigned last) {
    return (Record){first, 0xabcdef24u, last};
}

WideCall c_callback(void) {
    return c_wide;
}

int gnu_probe(void) {
    for (unsigned index = 0; index < 32; index++) {
        unsigned first = 0x81234567u + index;
        unsigned last = 0xfeed1234u - index;
        Record record = ir_record(first, last);
        if (ir_wide(first, last) != wide_value(first, last)) return 1;
        if (record.first != first || record.middle != 0xabcdef24u || record.last != last) return 2;
        if (ir_checks()) return 3;
        if (ir_single((Aligned){(int)index}).value != index + 0.25f) return 4;
        Tagged tagged = ir_tagged((Tagged){{10, 11, 12}, (unsigned char)index});
        if (tagged.bytes[2] != 12 + index || tagged.tag != index) return 5;
    }
    return 0;
}
