#include <assert.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

typedef struct block_header {
    size_t size;               // payload 大小 也就是使用者會拿到的空間
    int free;                  // 1代表可以用 0代表無法
    struct block_header *next; // 往前走訪找空位
    struct block_header *prev; // 往後走 merge時會用到
} block_header;

#define ALIGN8(x) (((x) + 7) & ~7) // 把數字align (無條件進位)到8的倍數
#define BLOCK_SIZE ALIGN8(sizeof(block_header)) // block header這個結構會使用到的大小並對齊到8的倍數
#define CHUNK_SIZE (64 * 1024) // 目的是一次跟os要多一點的heap空間 才不會一直呼叫sbrk 導致執行很久

// static:只在這個檔案內可見
// 每個 thread 自己有一份 g_head，thread建立時才會建立
// g_head的用途是記錄所有 block 的頭

static __thread block_header *g_head = NULL;

// 只用來保護 sbrk，確保同一時間只有一個thread能呼叫sbrk
// PTHREAD_MUTEX_INITIALIZER為PTHREAD提供的macro
static pthread_mutex_t sbrk_lock = PTHREAD_MUTEX_INITIALIZER;

// 透過sbrk擴充heap size 且回傳新建立的block
static block_header *extend_heap_size(size_t size) {
   
    // 我們實際向os要的總大小 = header + payload(回傳給使用者的大小)
    size_t total = BLOCK_SIZE + size;

    // 至少要一個 CHUNK_SIZE 這麼大，避免一直叫 sbrk
    if (total < CHUNK_SIZE) {
        total = CHUNK_SIZE;
    }

    pthread_mutex_lock(&sbrk_lock); // 上鎖
    void *extended = sbrk(total); // 若跟os要成功則會回傳之前program break的位址(也就是該空間的起始位址)
    pthread_mutex_unlock(&sbrk_lock);

    if (extended == (void *)-1) { // sbrk失敗時
        return NULL;
    }

    // 整塊記憶體從 extended 開始
    block_header *block = (block_header *)extended;
    block->size = total - BLOCK_SIZE;   // 整塊 payload 大小
    block->free = 1;                   
    block->next = NULL;
    block->prev = NULL;

    // 插到每個thread自己的尾巴
    if (!g_head) {
        g_head = block;
    } else {
        block_header *cur = g_head;
        while (cur->next) { // 讓cur到最後一個block
            cur = cur->next;
        }
        cur->next = block;
        block->prev = cur;
    }

    return block;   // 回傳這個新的 free block
}


// 找到空間夠又是free的block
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

// 將太大的block切割成兩塊 前面為需要的 後面是新的
void split_block(block_header *block, size_t wanted_size) {
  uint8_t *block_addr = (uint8_t *)block; // 轉換指標型態 讓後續是1 byte 1 byte操作 例如+1 = +1byte
  block_header *new_block = (block_header *)(block_addr + BLOCK_SIZE + wanted_size); // 原本block起始位址 + header + 想要的size

  new_block->free = 1;
  new_block->size = block->size - wanted_size - BLOCK_SIZE; // 原本總大小-使用者拿走的(header+payload)

  new_block->prev = block;
  new_block->next = block->next;
  if(new_block->next) {
    new_block->next->prev = new_block;
  }
  
  block->next = new_block;
  block->size = wanted_size;  
}

// 在free list找 沒找到再跟os要
void *malloc(size_t size) {
    if (size == 0)
        return NULL;

    size = ALIGN8(size);

    // 先在這個thread的free list裡找
    block_header *block = find_free_block(size);

    // 如果找不到，就向os要一塊大的block
    if (!block) {
        block = extend_heap_size(size);
        if (!block) {
            return NULL;
        }
    }
    // 如果是跟os要的一次會拿到64kb 所以要切
    // BLOCK_SIZE是header的大小 拿到的block比需要的(size)多 BLOCK_SIZE+8 就分割
    // 意思是可以再切一塊就切 因為一塊的基本單位是8 bytes
    if (block->size >= size + BLOCK_SIZE + 8) {
        split_block(block, size);
    }

    block->free = 0;
    // 指標+1是移動一個該型別(block_header)大小的距離 再轉為(void *)
    return (void *)(block + 1);  // 回傳 payload位址 (跳過header)
}

// 分配 nitems * nsize bytes，並且把內容全部清成 0
// 等價於malloc + memset(0)

void *calloc(size_t nitems, size_t nsize) {
 
  if(nitems == 0 || nsize == 0) return NULL; // check不合理的請求
  // check nitems * nisze 不會overflow
  if(nsize != 0 && nitems >= SIZE_MAX / nsize) { // check overflow
    return NULL;
  }
  size_t total = nitems * nsize;
  
  void *ptr = malloc(total);

  if(ptr) {
    memset(ptr, 0, total); // 從ptr開始填入total個byte 填0
  }

  return ptr;
}

// 避免碎片化 合併時左邊右邊都看
void merge(block_header *block) {
  // merge next 要實體記憶體為相鄰才merge
  if(block->next && block->next->free &&
     ((char*)block + BLOCK_SIZE + block->size == block->next)) { // 最後一項為確認實體相鄰
      // 轉為char* 的目的是讓指標相加的時候單位是1 byte
      block_header *next_block = block->next; 

      block->size += next_block->size + BLOCK_SIZE; // 更新合併後的大小 因為後半段全部變成payload所以全加

      block->next = next_block->next;
      if(block->next) { // 合併完 後面還有block就要設定
        block->next->prev = block;
      }
  }
  // merge prev 這邊的邏輯都是右邊的合併到左邊的
  if(block->prev && block->prev->free &&
    ((char*)block - block->prev->size - BLOCK_SIZE == block->prev)) {
      block_header *prev_block = block->prev;
      prev_block->size += block->size + BLOCK_SIZE;
      prev_block->next = block->next;
      if(prev_block->next) {
        prev_block->next->prev = prev_block;
      }
    }
}

// free只是在改metadata的資訊
void free(void *ptr) {
  if(!ptr) {
    return;
  }
  
  block_header *temp = (block_header *)ptr - 1; // 拿到block起始位址 ptr是payload位址
  temp->free = 1;
  merge(temp);

  return;
}

// size比原本空間大就要一塊新的記憶體  size比原本的小就不處理
void *realloc(void *ptr, size_t size) {
  // ptr是空的就直接給他一塊記憶體空間
  if(!ptr) {
    return malloc(size);
  }
  if(size == 0) {
    return NULL;
  }
  // 保留old block的資訊
  block_header *old_block = (block_header*) ptr - 1;
  size_t old_block_size = old_block->size;

  if(old_block_size >= size) { // 原本block大小 大於 要重新分配的就直接回傳
    return ptr;
  }

  void *new_block = malloc(size); // 要了一個size大小的記憶體空間
  if(!new_block) {
    return NULL;
  }
  memcpy(new_block, ptr, old_block_size); // 從 ptr 開始，把 old_block_size 個 bytes 複製到 new_block。
  free(ptr); // 把原本的free掉
  return new_block;
}

