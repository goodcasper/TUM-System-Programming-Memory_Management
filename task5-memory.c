#include <assert.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>



#define ALIGN8(x) (((x) + 7) & ~7)




typedef struct block_header {
    size_t size;               // payload size
    int free;                  // 1 = free, 0 = used
    struct block_header *next; // next free block
    struct block_header *prev; // previous free block
} block_header;

#define BLOCK_SIZE ALIGN8(sizeof(block_header))
#define CHUNK_SIZE (64 * 1024)
// 每個 thread 自己有一份 g_head
static __thread block_header *g_head = NULL;

// 只用來保護 sbrk
static pthread_mutex_t sbrk_lock = PTHREAD_MUTEX_INITIALIZER;
// static block_header *g_head = NULL; // 用這個指標來管理所有free block
// 每個block間 都有next prev連接 這邊同時用g_head來管理所有free block

/*
 * extend_heap_size:
 */

static block_header *extend_heap_size(size_t size) {
    // size = 想要的 payload 大小（已經在 malloc 裡對齊過）

    // 我們實際向 OS 要的總大小 = header + payload
    size_t total = size + BLOCK_SIZE;

    // 至少要一個 CHUNK_SIZE 這麼大，避免一直叫 sbrk
    if (total < CHUNK_SIZE) {
        total = CHUNK_SIZE;
    }

    pthread_mutex_lock(&sbrk_lock);
    void *extended = sbrk(total);
    pthread_mutex_unlock(&sbrk_lock);

    if (extended == (void *)-1) {
        return NULL;
    }

    // 整塊記憶體從 extended 開始
    block_header *block = (block_header *)extended;
    block->size = total - BLOCK_SIZE;   // 整塊 payload 大小
    block->free = 1;                    // 先當成 free block
    block->next = NULL;
    block->prev = NULL;

    // 插到「這個 thread」自己的 free list（g_head）尾巴
    if (!g_head) {
        g_head = block;
    } else {
        block_header *cur = g_head;
        while (cur->next) {
            cur = cur->next;
        }
        cur->next = block;
        block->prev = cur;
    }

    return block;   // 回傳這個新的 free block
}



block_header *find_free_block(size_t size) {
  block_header *curr = g_head;
  // first fit
  while(curr) {
    if(curr->free && curr->size >= size) {
      return curr;
    }
    curr = curr->next;
  }
  return NULL;
}

void split_block(block_header *block, size_t wanted_size) {
  uint8_t *block_addr = (uint8_t *)block; // 轉換指標型態 讓後續是1 byte 1 byte操作 例如+1 = +1byte
  block_header *new_block = (block_header *)(block_addr + BLOCK_SIZE + wanted_size); // 原本block起始位址 + header + 想要的size

  new_block->free = 1;
  new_block->size = block->size - wanted_size - BLOCK_SIZE;

  new_block->prev = block;
  new_block->next = block->next;
  if(new_block->next) {
    new_block->next->prev = new_block;
  }
  
  block->next = new_block;
  block->size = wanted_size;  // ★ 加這行
}

void *malloc(size_t size) {
    if (size == 0)
        return NULL;

    size = ALIGN8(size);

    // 先在這個 thread 的 free list 裡找
    block_header *block = find_free_block(size);

    // 如果找不到，就向 OS 要一塊大的 chunk 掛進 free list，再找一次
    if (!block) {
        block = extend_heap_size(size);
        if (!block) {
            return NULL;
        }
        // 這時 extend_heap_size 已經把一個大的 free block 掛進 g_head 裡
        // 直接用那個 block 就可以了，也可以再呼叫 find_free_block(size) 重新找
        block = find_free_block(size);
        if (!block) {
            // 理論上不會發生，保險一下
            return NULL;
        }
    }

    // 這時 block 一定是 free block，且 block->size >= size
    if (block->size >= size + BLOCK_SIZE + 8) {
        // 太大 → 切成 [wanted block][新 free block]
        split_block(block, size);
    }

    block->free = 0;
    return (void *)(block + 1);  // 回傳 payload
}



void *calloc(size_t nitems, size_t nsize) {
  // dbg("enter calloc\n");
  if(nitems == 0 || nsize == 0) return NULL;
  if(nsize != 0 && nitems >= SIZE_MAX/nsize) { // check overflow
    return NULL;
  }
  size_t total = nitems * nsize;
  //fprintf(stderr, "[calloc] nitems=%zu, size=%zu\n", nitems, nsize);
  // dbg("before malloc\n");
  void *ptr = malloc(total);
  // dbg("after malloc\n");
  //fprintf(stderr, "[calloc] malloc returned %p\n", ptr);
  if(ptr) {
    memset(ptr, 0, total);
  }

  return ptr;
}
// void merge(block_header *block) {
//     // merge with next
//     if (block->next && block->next->free &&
//         (char *)block + BLOCK_SIZE + block->size == (char *)block->next) {

//         block_header *next_block = block->next;
//         block->size += next_block->size + BLOCK_SIZE;
//         block->next = next_block->next;
//         if (block->next) {
//             block->next->prev = block;
//         }
//     }

//     // merge with prev
//     if (block->prev && block->prev->free &&
//         (char *)block->prev + BLOCK_SIZE + block->prev->size == (char *)block) {

//         block_header *prev_block = block->prev;
//         prev_block->size += block->size + BLOCK_SIZE;
//         prev_block->next = block->next;
//         if (prev_block->next) {
//             prev_block->next->prev = prev_block;
//         }
//         // 如果你之後要用 coalesce 的回傳值，可以在這邊 return prev_block;
//     }
// }

void merge(block_header *block) {
  // merge next 要實體記憶體為相鄰才merge
  if(block->next && block->next->free &&
     ((char*)block + BLOCK_SIZE + block->size == block->next)) { // 最後一項為確認實體相鄰
      block_header *next_block = block->next; 

      block->size += next_block->size + BLOCK_SIZE;

      block->next = next_block->next;
      if(block->next) {
        block->next->prev = block;
      }
  }

  if(block->prev && block->prev->free &&
    ((char*)block - block->prev->size - BLOCK_SIZE == block->prev)) {
      block_header *prev_block = block->prev;
      prev_block->size += block->size + BLOCK_SIZE;
      prev_block->next = block->next;
      if(prev_block->next) {
        prev_block->next->prev = prev_block;
      }
    }


  // merge prev
}

void free(void *ptr) {

  if(!ptr) {
    return;
  }
  
  // pthread_mutex_lock(&global_lock);

  block_header *temp = (block_header *)ptr - 1; // 拿到block起始位址 ptr是payload位址
  temp->free = 1;
  merge(temp);
  // pthread_mutex_unlock(&global_lock);

  return;
}

void *realloc(void *ptr, size_t size) {

  if(!ptr) {
    return malloc(size);
  }
  if(size == 0) {
    return NULL;
  }

  // pthread_mutex_lock(&global_lock);

  block_header *old_block = (block_header*) ptr - 1;
  size_t old_block_size = old_block->size;

  if(old_block_size >= size) {
    // pthread_mutex_unlock(&global_lock);
    return ptr;
  }
  // pthread_mutex_unlock(&global_lock);

  void *new_block = malloc(size);
  if(!new_block) {
    return NULL;
  }
  memcpy(new_block, ptr, old_block_size);

  free(ptr);

  return new_block;
}

