#define NPROC        64  // maximum number of processes
#define NCPU          8  // maximum number of CPUs
#define NOFILE       16  // open files per process
#define NFILE       100  // open files per system
#define NINODE       50  // maximum number of active i-nodes
#define NDEV         10  // maximum major device number
#define ROOTDEV       1  // device number of file system root disk
#define MAXARG       32  // max exec arguments
#define MAXOPBLOCKS  10  // max # of blocks any FS op writes
#define LOGBLOCKS    (MAXOPBLOCKS*3)  // max data blocks in on-disk log
#define NBUF         (MAXOPBLOCKS*3)  // size of disk block cache
#define FSSIZE       2000  // size of file system in blocks
#define MAXPATH      128   // maximum file path name
#define USERSTACK    1     // user stack pages
#define NMLFQ        4     // number of mlfq
#define PRIORITYBOOST 128  // prirority boost of MLFQ scheduler
#define PAGE_FRAMES 1024 // Number of page frames in the frame table
#define SWAP_PAGES 16384  // Number of pages in the swap space (logical swap blocks)

// PA4 - disk scheduling + RAID
#define NSWAPDISKS      4       // Simulated disks for RAID
#define SIM_DISK_BLOCKS 1024      // Physical blocks per simulated disk (one block == one page)
#define NDISKREQ        2048      // Size of the disk request queue
#define DISK_LATENCY_C  5        // Rotational latency constant C

// Disk scheduling policies
#define DISK_SCHED_FCFS 0
#define DISK_SCHED_SSTF 1

// RAID levels
#define RAID_LEVEL_0 0
#define RAID_LEVEL_1 1
#define RAID_LEVEL_5 5
