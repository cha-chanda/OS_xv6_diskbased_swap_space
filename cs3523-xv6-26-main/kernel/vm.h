#include "types.h"
#include "param.h"

extern char end[]; // first address after kernel.
// defined by kernel.ld.

#define PA2FTIDX(pa) ((((uint64)pa) - (PGROUNDUP((uint64)end)))/PGSIZE)

#define FTIDX2PA(index) ((PGROUNDUP((uint64)end)) + (((uint64)index)*PGSIZE))

struct proc;
struct spinlock;

#define SBRK_EAGER 1
#define SBRK_LAZY  2

struct frame{
    int is_used;
    struct proc* proc;
    uint64 va;
    int ref_bit;
    uint64 pa;
    int next_free_index;
};

struct frame_table_t{
  struct frame frames[PAGE_FRAMES];
  int clockhand;
  int freelist_head;
};

// Swap index entry: PA4 stores the page data on the simulated disks,
// so this struct only keeps the metadata needed to locate it.
struct swap_page{
  int is_used;
  int pid;
  uint64 va;
  int block_id;          // logical swap block ID (== index into swap_space.pages)
  int next_free_index;
};

struct swap_space_t{
  struct swap_page pages[SWAP_PAGES];
  int freelist_head;
};

// One simulated disk for the RAID array.
struct sim_disk{
  char blocks[SIM_DISK_BLOCKS][PGSIZE];
  int online;            // 1 online, 0 simulated failure
  int head_pos;          // current disk head position (block number)
};

// A single pending disk request.
struct disk_request{
  int is_used;
  int is_write;
  int disk_id;
  int block_no;
  char *buf;             // page-sized scratch buffer
  int pid;
  int priority;          // from proc MLFQ level; smaller == higher priority
  int done;
  uint64 latency;
  int next;
};

struct disk_manager_t{
  struct sim_disk disks[NSWAPDISKS];

  struct disk_request reqs[NDISKREQ];
  int free_head;
  int pending_head;      // singly-linked pending list

  int sched_policy;      // FCFS / SSTF
  int raid_level;        // 0, 1, 5

  // Statistics
  uint64 disk_reads;
  uint64 disk_writes;
  uint64 total_latency;
  uint64 num_ops;
};

extern struct frame_table_t frame_table;
extern struct swap_space_t swap_space;
extern struct spinlock page_lock;
extern struct disk_manager_t disk_mgr;
extern struct spinlock disk_lock;
