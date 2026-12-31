#ifdef __cplusplus
extern "C" {
#endif

#ifndef FIFO_H
#define FIFO_H

#include <stdint.h>

typedef int fifo_int_t;

typedef volatile struct
{
	uint8_t *buffer;
	uint8_t *head_p;
	uint8_t *tail_p;
	uint8_t *next_p;
	uint8_t *end_p;
	fifo_int_t size;
} fifo_t;

#define FIFO_BARRIER_LOCAL()  __asm volatile("" ::: "memory")     // compiler only, M0+ byte loop
#define FIFO_BARRIER_SHARED() __asm volatile("dmb" ::: "memory")  // compiler + CPU, block functions

#define FIFO_ENQ_READY(fifo) \
	(fifo->next_p != fifo->tail_p)

#define FIFO_ENQ_BYTE(fifo) \
	FIFO_BARRIER_LOCAL(); /* data before head_p */ \
	fifo->head_p = fifo->next_p++; \
	if (fifo->next_p == fifo->end_p) { \
		fifo->next_p = fifo->buffer; \
	}

#define FIFO_DEQ_READY(fifo) \
	(fifo->head_p != fifo->tail_p)

#define FIFO_DEQ_BYTE(fifo) \
	uint8_t *tail_p = fifo->tail_p + 1; \
	if (tail_p == fifo->end_p) { \
		tail_p = fifo->buffer; \
	} \
	FIFO_BARRIER_LOCAL(); /* finish reading before freeing the space */ \
	fifo->tail_p = tail_p;

void fifo_init(fifo_t *fifo, uint8_t *buffer, fifo_int_t size);
fifo_int_t fifo_enq(fifo_t *fifo, uint8_t *buffer, fifo_int_t byte_count);
fifo_int_t fifo_deq(fifo_t *fifo, uint8_t *buffer, fifo_int_t byte_count);
fifo_int_t fifo_space(fifo_t *fifo);
fifo_int_t fifo_size(fifo_t *fifo);
fifo_int_t fifo_count(fifo_t *fifo);
void fifo_flush(fifo_t *fifo);

#endif

#ifdef __cplusplus
}
#endif
