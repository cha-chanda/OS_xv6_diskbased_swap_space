// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"
#include "proc.h"
#include "vm.h"

struct frame_table_t frame_table;

struct swap_space_t swap_space;

struct spinlock page_lock;

void
frametableinit(void)
{
  frame_table.clockhand = 0;

  struct frame *f;
  char *p;
  int index = 0;
  p = (char*)PGROUNDUP((uint64)end);

  while(p + PGSIZE <= ((char*)PHYSTOP)){
    f = &(frame_table.frames[index]);
    memset((void*)p, 1, PGSIZE);

    f->pa = (uint64)p;
    f->is_used = 0;
    f->proc = 0;
    f->ref_bit = 0;
    f->va = (uint64)0;
    f->next_free_index = index + 1;

    index++;
    p += PGSIZE;

    if(index == PAGE_FRAMES) break;
  }

  if(index > 0) {
    frame_table.freelist_head = (index > 0 ? 0 : -1);
    frame_table.frames[index - 1].next_free_index = -1;
  }
}

void
swapspaceinit(void)
{
  swap_space.freelist_head = 0;
  struct swap_page* p;
  int index = 0;
  for(p = swap_space.pages; p <= &(swap_space.pages[SWAP_PAGES-1]); p++){
    p->pid = 0;
    p->va = (uint64)0;
    p->is_used = 0;
    p->block_id = index;        // logical swap block id == array index
    if(p == &(swap_space.pages[SWAP_PAGES-1])){
      p->next_free_index = -1;
    }
    else{
      p->next_free_index = index+1;
    }
    index++;
  }
}

void
kinit()
{
  initlock(&page_lock,"frametable_swapspace");
  frametableinit();
  swapspaceinit();
  diskmgr_init();        // PA4: simulated disk array + scheduler
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP){
    if((uint64)pa >= PHYSTOP){
      printf("kfree: invalid physical address");
    }
    else if((uint64)pa < (uint64)end){
      printf("kfree: trying to free kernel code or data");
    }
    else{
      printf("kfree: not page aligned");
    }
    panic("kfree");
  }

  memset(pa, 1, PGSIZE);

  int index = PA2FTIDX(pa);
  struct frame* f;

  acquire(&page_lock);
  f = &(frame_table.frames[index]);

  struct proc *p = f->proc;

  if(p != 0){
    p->resident_pages--;
  }

  f->is_used = 0;
  f->proc = 0;
  f->ref_bit = 0;
  f->va = (uint64)0;

  f->next_free_index = frame_table.freelist_head;
  frame_table.freelist_head = index;

  release(&page_lock);

}


uint64
swap_out(int index){

  struct frame *f = &(frame_table.frames[index]);
  struct proc *p = f->proc;

  int swap_idx = swap_space.freelist_head;

  if(swap_idx == -1){
    return -1;
  }

  struct swap_page *pg = &(swap_space.pages[swap_idx]);

  swap_space.freelist_head = pg->next_free_index;
  pg->is_used = 1;
  pg->pid = p->pid;
  pg->va = f->va;
  pg->block_id = swap_idx;

  // Write the evicted page out to the simulated RAID array.  We keep
  // page_lock held so that concurrent swap_in / swap_copy cannot see the
  // entry as allocated before the disk write has committed.
  // raid_write takes disk_lock only; no deadlock with page_lock.
  if(raid_write(pg->block_id, (char*)f->pa) < 0){
    pg->is_used = 0;
    pg->pid = 0;
    pg->va = 0;
    pg->next_free_index = swap_space.freelist_head;
    swap_space.freelist_head = swap_idx;
    return -1;
  }

  p->pages_evicted++;
  p->pages_swapped_out++;
  p->resident_pages--;

  return 0;
}


// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{

  int index;
  uint64 pa = 0;

  acquire(&page_lock);
  index = frame_table.freelist_head;

  if(index != -1){
    frame_table.freelist_head = frame_table.frames[index].next_free_index;
    frame_table.frames[index].is_used = 1;
    frame_table.frames[index].ref_bit = 1;
    release(&page_lock);
    pa = FTIDX2PA(index);
    memset((char*)pa, 5, PGSIZE);
    return (void*)pa;
  }

  int passes = 2;
  while(passes > 0){

    int mxlevel = -1;
    int mxlevel_index = -1;
    struct proc *p;
    struct frame *f;

    for(int i = 0; i<PAGE_FRAMES; i++){
      index = (frame_table.clockhand + i)%PAGE_FRAMES;
      f = &(frame_table.frames[index]);
      p = frame_table.frames[index].proc;
      if(p != 0){
        pte_t *pte = walk(p->pagetable,f->va,0);
        if((pte!=0) && ((*pte)&(PTE_V)) && ((*pte)&(PTE_U))){

          if(*pte & PTE_A){
            f->ref_bit = 1;
            *pte &= ~PTE_A;
            sfence_vma();
          }

          if((f->ref_bit == 0) && (*pte & PTE_X) == 0){
            if(mxlevel < p->level){
              mxlevel = p->level;
              mxlevel_index = index;
            }
          }
        }
      }
    }

    if(mxlevel != -1){

      struct frame *f = &(frame_table.frames[mxlevel_index]);
      pte_t *pte = walk(f->proc->pagetable,f->va,0);
      if(pte != 0){
        int flags = PTE_FLAGS(*pte);
        *pte = (flags & ~PTE_V) | PTE_S;
        sfence_vma();
      }


      // swap out
      if(swap_out(mxlevel_index) == -1){
        if(pte != 0){
          int flags = PTE_FLAGS(*pte);
          *pte = (flags & ~PTE_S) | PTE_V;
          sfence_vma();
        }
        release(&page_lock);
        return 0;
      }


      f->is_used = 1;
      f->ref_bit = 1;
      pa = f->pa;
      f->proc = 0;
      f->va = 0;

      frame_table.clockhand = (mxlevel_index + 1) % PAGE_FRAMES;

      release(&page_lock);

      memset((char*)f->pa,5,PGSIZE);
      break;
    }

    passes--;

    if(passes == 0 && mxlevel == -1){
      release(&page_lock);
      return 0;
    }

    for(int i = 0; i < PAGE_FRAMES; i++){
      if(frame_table.frames[i].proc != 0){
         frame_table.frames[i].ref_bit = 0;
      }
    }
  }

  return (void*)pa;

}
