/* Lowest priority first, breaking ties by index. */
#ifndef MIN_HEAP_H
#define MIN_HEAP_H

#include "ir.h"

typedef struct {
    double priority;
    uint32_t index;
} HeapItem;

typedef VECTOR(HeapItem) MinHeap;

static inline bool heap_before(HeapItem first, HeapItem second) {
    return first.priority < second.priority || (first.priority == second.priority && first.index < second.index);
}

static inline void heap_push(Arena *arena, MinHeap *heap, HeapItem item) {
    uint32_t index = heap->length;
    VECTOR_PUSH(arena, *heap, item);
    while (index && heap_before(item, heap->data[(index - 1) / 2])) {
        heap->data[index] = heap->data[(index - 1) / 2];
        index = (index - 1) / 2;
    }
    heap->data[index] = item;
}

static inline void heap_sift_down(MinHeap *heap, uint32_t index) {
    HeapItem item = heap->data[index];
    while (index < heap->length / 2) {
        uint32_t child = 2 * index + 1;
        if (child + 1 < heap->length && heap_before(heap->data[child + 1], heap->data[child])) child++;
        if (!heap_before(heap->data[child], item)) break;
        heap->data[index] = heap->data[child];
        index = child;
    }
    heap->data[index] = item;
}

static inline HeapItem heap_pop(MinHeap *heap) {
    HeapItem first = heap->data[0];
    heap->data[0] = heap->data[--heap->length];
    heap_sift_down(heap, 0);
    return first;
}

#endif
