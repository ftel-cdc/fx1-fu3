// npu_sim.c — Software simulation of FX1 NPU Systolic Array
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef TILE_SIZE
#define TILE_SIZE 64
#endif
#define MAX_OUTBUF_FIFO 4

#ifndef MAX_INBUF_SIZE
#define MAX_INBUF_SIZE (TILE_SIZE * TILE_SIZE * 2)
#endif

// SA internal state
static int8_t  g_inbuf[MAX_INBUF_SIZE];  // [0..TILE_SIZE*TILE_SIZE-1]=A, [TILE_SIZE*TILE_SIZE..]=B
static int32_t g_PSUM[TILE_SIZE][TILE_SIZE];
static int32_t g_outbuf_fifo[MAX_OUTBUF_FIFO][TILE_SIZE * TILE_SIZE];
static int     g_matmuls_per_fifo[MAX_OUTBUF_FIFO];
static int g_outbuf_head = 0;
static int g_outbuf_tail = 0;

// State machine flags
static int g_a_loaded = 0;   // 1 if A tile is ready
static int g_b_loaded = 0;   // 1 if B tile is ready
static int g_matmul_since_recv = 0; // number of matmuls since last recv

// Statistics
static uint64_t g_send_count   = 0;
static uint64_t g_recv_count   = 0;
static uint64_t g_matmul_count = 0;

static inline void *get_data_ptr_and_strides(int64_t rank, void *desc_ptr, size_t elem_size, int64_t *stride0, int64_t *stride1, int64_t *size0, int64_t *size1) {
    char    *base    = (char *)desc_ptr;
    void    *aligned = *(void **)(base + 8);      // field[1] = aligned pointer
    int64_t  offset  = *(int64_t *)(base + 16);   // field[2] = offset in elements
    if (rank >= 2) {
        *size0   = *(int64_t *)(base + 24 + 0 * 8);
        *size1   = *(int64_t *)(base + 24 + 1 * 8);
        *stride0 = *(int64_t *)(base + 24 + rank * 8 + 0 * 8);
        *stride1 = *(int64_t *)(base + 24 + rank * 8 + 1 * 8);
    } else {
        *size0 = 1; *size1 = 1;
        *stride0 = 0; *stride1 = 1;
    }
    return (char *)aligned + offset * elem_size;
}

static void sa_matmul_accumulate(void) {
    // Accumulate A * B into g_PSUM
    int8_t (*A)[TILE_SIZE] = (int8_t (*)[TILE_SIZE])(g_inbuf + 0);
    int8_t (*B)[TILE_SIZE] = (int8_t (*)[TILE_SIZE])(g_inbuf + TILE_SIZE * TILE_SIZE);
    for (int m = 0; m < TILE_SIZE; m++)
        for (int n = 0; n < TILE_SIZE; n++) {
            int32_t acc = 0;
            for (int k = 0; k < TILE_SIZE; k++)
                acc += (int32_t)A[m][k] * (int32_t)B[k][n];
            g_PSUM[m][n] += acc;
        }
    g_matmul_count++;
    g_matmul_since_recv++;
    g_a_loaded = 0;
    g_b_loaded = 0;
}

void dma_init(int32_t dma_addr, int32_t dma_input_addr, int32_t dma_input_buf_size,
              int32_t dma_output_addr, int32_t dma_output_buf_size) {
    memset(g_inbuf,  0, sizeof(g_inbuf));
    memset(g_PSUM,   0, sizeof(g_PSUM));
    memset(g_outbuf_fifo, 0, sizeof(g_outbuf_fifo));
    memset(g_matmuls_per_fifo, 0, sizeof(g_matmuls_per_fifo));
    g_outbuf_head = 0;
    g_outbuf_tail = 0;
    g_a_loaded = g_b_loaded = g_matmul_since_recv = 0;
    g_send_count = g_recv_count = g_matmul_count = 0;
}

void dma_free(void) {
    fprintf(stderr, "[npu_sim] sends=%llu recvs=%llu matmuls=%llu\n",
            (unsigned long long)g_send_count,
            (unsigned long long)g_recv_count,
            (unsigned long long)g_matmul_count);
}

int32_t copy_to_inbuffer_i32(int64_t rank, void *desc_ptr, int32_t cache_id) {
    int64_t s0, s1, size0, size1;
    void *src = get_data_ptr_and_strides(rank, desc_ptr, sizeof(int8_t), &s0, &s1, &size0, &size1);

    int32_t offset = cache_id * TILE_SIZE * TILE_SIZE;
    int64_t n_elems = size0 * size1;

    // Zero out the tile to prevent garbage reads
    memset(g_inbuf + offset, 0, TILE_SIZE * TILE_SIZE);

    // Simple 1D flat copy
    memcpy(g_inbuf + offset, src, n_elems * sizeof(int8_t));

    if (cache_id == 0) {
        g_a_loaded = 1;
    } else {
        g_b_loaded = 1;
    }
    return TILE_SIZE * TILE_SIZE;
}

int32_t dma_start_send(int32_t n, int32_t cache_id) {
    g_send_count++;
    if (cache_id == 1 && g_a_loaded && g_b_loaded) {
        sa_matmul_accumulate();
    }
    return n;
}

void dma_wait_send(void) {}

int32_t dma_start_recv(int32_t n, int32_t cache_id) {
    memcpy(g_outbuf_fifo[g_outbuf_head], g_PSUM, sizeof(g_PSUM));
    g_matmuls_per_fifo[g_outbuf_head] = g_matmul_since_recv;
    g_outbuf_head = (g_outbuf_head + 1) % MAX_OUTBUF_FIFO;
    memset(g_PSUM, 0, sizeof(g_PSUM));
    g_matmul_since_recv = 0;
    g_recv_count++;
    return n;
}

void dma_wait_recv(void) {}

int32_t copy_from_outbuffer_i32(int64_t rank, void *desc_ptr, int32_t cache_id) {
    int64_t s0, s1, size0, size1;
    void *dst = get_data_ptr_and_strides(rank, desc_ptr, sizeof(int32_t), &s0, &s1, &size0, &size1);
    int32_t *outbuf_to_read = (int32_t *)g_outbuf_fifo[g_outbuf_tail];
    int64_t n_elems = size0 * size1;

    int32_t *dst_flat = (int32_t *)dst;
    for (int64_t i = 0; i < n_elems; i++) {
        dst_flat[i] += outbuf_to_read[i];
    }
    g_outbuf_tail = (g_outbuf_tail + 1) % MAX_OUTBUF_FIFO;
    return n_elems;
}

#define MAX_POOL_SIZES 32
#define POOL_DEPTH 16

struct BufferPool {
    size_t size;
    void *ptrs[POOL_DEPTH];
    int next_idx;
};

static struct BufferPool g_pools[MAX_POOL_SIZES];
static int g_pool_count = 0;

extern void *__libc_malloc(size_t);
void *malloc(size_t size) {
    struct BufferPool *pool = NULL;
    for (int i = 0; i < g_pool_count; i++) {
        if (g_pools[i].size == size) {
            pool = &g_pools[i];
            break;
        }
    }
    
    if (!pool) {
        if (g_pool_count < MAX_POOL_SIZES) {
            pool = &g_pools[g_pool_count++];
            pool->size = size;
            for (int j = 0; j < POOL_DEPTH; j++) {
                pool->ptrs[j] = __libc_malloc(size);
                if (pool->ptrs[j]) {
                    memset(pool->ptrs[j], 0, size);
                }
            }
            pool->next_idx = 0;
        }
    }
    
    if (pool) {
        void *ptr = pool->ptrs[pool->next_idx];
        memset(ptr, 0, size);
        pool->next_idx = (pool->next_idx + 1) % POOL_DEPTH;
        return ptr;
    }
    
    return __libc_malloc(size);
}

extern void __libc_free(void *);
void free(void *ptr) {
    if (!ptr) return;
    for (int i = 0; i < g_pool_count; i++) {
        for (int j = 0; j < POOL_DEPTH; j++) {
            if (g_pools[i].ptrs[j] == ptr) {
                return;
            }
        }
    }
    __libc_free(ptr);
}
