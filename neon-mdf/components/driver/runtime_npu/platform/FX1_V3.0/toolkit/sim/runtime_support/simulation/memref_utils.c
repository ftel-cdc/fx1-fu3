// memref_utils.c — Implements memrefCopy used by MLIR-generated code.
#include <stdint.h>
#include <string.h>
#include <stddef.h>

typedef struct {
    void    *allocated;
    void    *aligned;
    intptr_t offset;
} MemRefDescHdr;

void memrefCopy(int64_t element_size, void *src_unranked, void *dst_unranked) {
    int64_t  rank     = *(int64_t *)src_unranked;
    void    *src_desc = *((void **)src_unranked + 1);
    void    *dst_desc = *((void **)dst_unranked + 1);

    void    *src_aligned = *((void **)src_desc + 1);
    void    *dst_aligned = *((void **)dst_desc + 1);
    intptr_t src_offset  = *((intptr_t *)src_desc + 2);
    intptr_t dst_offset  = *((intptr_t *)dst_desc + 2);

    intptr_t *src_sizes  = (intptr_t *)src_desc + 3;
    intptr_t *src_strides= src_sizes + rank;
    intptr_t *dst_sizes  = (intptr_t *)dst_desc + 3;
    intptr_t *dst_strides= dst_sizes + rank;

    char *src_data = (char *)src_aligned + src_offset * element_size;
    char *dst_data = (char *)dst_aligned + dst_offset * element_size;

    if (rank == 1) {
        for (intptr_t i = 0; i < src_sizes[0]; i++) {
            memcpy(dst_data + i * dst_strides[0] * element_size,
                   src_data + i * src_strides[0] * element_size,
                   element_size);
        }
    } else if (rank == 2) {
        for (intptr_t i = 0; i < src_sizes[0]; i++) {
            for (intptr_t j = 0; j < src_sizes[1]; j++) {
                memcpy(dst_data + (i * dst_strides[0] + j * dst_strides[1]) * element_size,
                       src_data + (i * src_strides[0] + j * src_strides[1]) * element_size,
                       element_size);
            }
        }
    } else if (rank == 3) {
        for (intptr_t i = 0; i < src_sizes[0]; i++) {
            for (intptr_t j = 0; j < src_sizes[1]; j++) {
                for (intptr_t k = 0; k < src_sizes[2]; k++) {
                    memcpy(dst_data + (i * dst_strides[0] + j * dst_strides[1] + k * dst_strides[2]) * element_size,
                           src_data + (i * src_strides[0] + j * src_strides[1] + k * src_strides[2]) * element_size,
                           element_size);
                }
            }
        }
    } else if (rank == 4) {
        for (intptr_t i = 0; i < src_sizes[0]; i++) {
            for (intptr_t j = 0; j < src_sizes[1]; j++) {
                for (intptr_t k = 0; k < src_sizes[2]; k++) {
                    for (intptr_t l = 0; l < src_sizes[3]; l++) {
                        memcpy(dst_data + (i * dst_strides[0] + j * dst_strides[1] + k * dst_strides[2] + l * dst_strides[3]) * element_size,
                               src_data + (i * src_strides[0] + j * src_strides[1] + k * src_strides[2] + l * src_strides[3]) * element_size,
                               element_size);
                    }
                }
            }
        }
    } else {
        intptr_t n_elements = 1;
        for (int64_t i = 0; i < rank; i++) {
            n_elements *= src_sizes[i];
        }
        memcpy(dst_data, src_data, n_elements * element_size);
    }
}
