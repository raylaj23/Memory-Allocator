// SPDX-License-Identifier: BSD-3-Clause
// STEFAN RAILEANU 323CC
#include "osmem.h"
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "block_meta.h"

#define ALIGNMENT 8
#define ALIGN(size) (((size) + (ALIGNMENT - 1)) & ~(ALIGNMENT - 1))
#define META_SIZE (ALIGN(sizeof(struct block_meta)))
#define MMAP_THRESHOLD (128 * 1024)

void *head;

struct block_meta *get_block_ptr(void *ptr)
{
	return (struct block_meta *)ptr - 1;
}

struct block_meta *find_free_block(struct block_meta **last, size_t size)
{
	struct block_meta *curr = head;

	while (curr && !(curr->status == STATUS_FREE && curr->size >= size)) {
		*last = curr;
		curr = curr->next;
	}

	return curr;
}

struct block_meta *req_size(struct block_meta *last, size_t total_size,
		size_t size, int prealloc)
{
	struct block_meta *block;

	// extend the last block from the heap
	if ((last && last->status == STATUS_FREE && !last->next) || prealloc == -2) {
		size_t extend_size = ALIGN(size - last->size);
		void *request = sbrk(extend_size);

		DIE(request == (void *)-1, "sbrk");

		block = last;
		block->status = STATUS_ALLOC;
		block->size = size;
		return block;
	}

	if ((total_size < MMAP_THRESHOLD || prealloc) && prealloc != -1) {
		block = sbrk(0);
		void *request = sbrk(total_size);

		DIE(request == (void *)-1, "sbrk");

		block->status = STATUS_ALLOC;

	} else {
		block = mmap(NULL, total_size, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANON, -1, 0);
		DIE(block == MAP_FAILED, "mmap");

		block->status = STATUS_MAPPED;
		block->size = size;
		block->next = NULL;
		block->prev = NULL;
		return block;
	}

	if (last)
		last->next = block;
	block->size = size;
	block->next = NULL;
	block->prev = last;
	return block;
}

void split(struct block_meta *block, size_t total_size, size_t allocate_size,
		struct block_meta *next)
{
	// get the address right after the used memory
	struct block_meta *splited =
		(struct block_meta *)((char *)block + total_size);

	splited = (struct block_meta *)ALIGN((size_t)splited);

	if (allocate_size == MMAP_THRESHOLD)
		splited->size = MMAP_THRESHOLD - total_size - META_SIZE;
	else
		splited->size = allocate_size - total_size;

	splited->status = STATUS_FREE;
	splited->next = next;
	splited->prev = block;

	if (block->next)
		block->next->prev = splited;

	block->next = splited;
}

void *os_malloc(size_t size)
{
	if (size <= 0)
		return NULL;

	struct block_meta *block;

	// align the whole memory block size -> metadata + allocated mem
	size = ALIGN(size);
	size_t total_size = size + META_SIZE;

	// the list is empty => prealloc
	if (!head) {
		if (total_size < MMAP_THRESHOLD) {
			block = req_size(NULL, MMAP_THRESHOLD, size, 1);

			// split the block
			if (MMAP_THRESHOLD - total_size >= META_SIZE + ALIGNMENT)
				split(block, total_size, MMAP_THRESHOLD, NULL);

			// set the head of the list with the first block allocated from heap
			head = block;
		} else {
			block = req_size(NULL, total_size, size, 0);
		}

	} else {
		struct block_meta *last = head;

		if (size >= MMAP_THRESHOLD) {
			block = req_size(last, total_size, size, -1);
			return (block + 1);
		}
		// search any free block to fit
		block = find_free_block(&last, size);

		// doesnt fit or doesnt exist free block
		if (!block) {
			// allocate at the end of the list (last will be the last block here)
			block = req_size(last, total_size, size, 0);

		} else {
			block->status = STATUS_ALLOC;

			// split the block
			if (block->size - size >= META_SIZE + ALIGNMENT) {
				split(block, total_size, block->size, block->next);
				block->size = size;
			}
		}
	}
	// allocated memory starts after the metadata
	return (block + 1);
}

void os_free(void *ptr)
{
	if (!ptr)
		return;

	struct block_meta *block = get_block_ptr(ptr);

	if (block->status == STATUS_ALLOC) {
		block->status = STATUS_FREE;

		// coalesce with the next block
		if (block->next && block->next->status == STATUS_FREE) {
			block->size += block->next->size + META_SIZE;
			block->next = block->next->next;
			if (block->next)
				block->next->prev = block;
		}

		// coalesce with the prev block
		if (block->prev && block->prev->status == STATUS_FREE) {
			block->prev->size += block->size + META_SIZE;
			block->prev->next = block->next;
			if (block->next)
				block->next->prev = block->prev;
		}

	} else if (block->status == STATUS_MAPPED) {
		size_t total_size = ALIGN(block->size + META_SIZE);

		munmap(block, total_size);
	}
}

void *os_calloc(size_t nmemb, size_t size)
{
	if (nmemb == 0 || size == 0)
		return NULL;

	size_t total_size = nmemb * size;
	void *ptr;

	if (ALIGN(total_size) + META_SIZE < 4096)
		ptr = os_malloc(total_size);

	else
		ptr = req_size(NULL, ALIGN(total_size + META_SIZE), total_size, -1) + 1;

	// set the allocated memory to 0
	memset(ptr, 0, total_size);
	return ptr;
}

void *os_realloc(void *ptr, size_t size)
{
	if (size == 0) {
		os_free(ptr);
		return NULL;
	}

	if (!ptr)
		return os_malloc(size);

	// get the block metadata
	struct block_meta *block = get_block_ptr(ptr);

	if (block->status == STATUS_FREE)
		return NULL;

	size = ALIGN(size);
	size_t total_size = size + META_SIZE;

	// the block is mmaped
	if (block->status == STATUS_MAPPED && size < MMAP_THRESHOLD) {
		void *new = os_malloc(size);

		memcpy(new, ptr, block->size < size ? block->size : size);
		os_free(ptr);
		return new;
	}

	// we have enough space
	if (block->size >= size && size < MMAP_THRESHOLD) {
		// to do split the block
		if (block->size - size >= META_SIZE + ALIGNMENT) {
			split(block, total_size, block->size, block->next);
			block->size = size;
		}
		return ptr;
	}

	// try first to extend the block if is the last one
	if (!block->next && size < MMAP_THRESHOLD) {
		block = req_size(block, total_size, size, -2);
		return ptr;
	}

	// try to extend the block with the next one and split if is possible
	if (block->next && block->next->status == STATUS_FREE && size < MMAP_THRESHOLD) {
		size_t extend_size = ALIGN(size - block->size);

		if (block->next->size + META_SIZE >= extend_size) {
			// first do coalesce
			block->size += block->next->size + META_SIZE;
			block->next = block->next->next;
			if (block->next)
				block->next->prev = block;

			// split it after the coalesce if is possible
			if (block->size - size >= META_SIZE + ALIGNMENT) {
				split(block, total_size, block->size, block->next);
				block->size = size;
			}

			return ptr;
		}
	}

	// allocate new memory
	void *new = os_malloc(size);

	memcpy(new, ptr, block->size < size ? block->size : size);
	os_free(ptr);
	return new;
}
