// PA4 test driver (repurposed stressfs).
//
// Exercises the disk-backed swap, disk scheduler (FCFS vs SSTF), and
// RAID 0 / 1 / 5 implementations.  Run it from the xv6 shell:
//
//     $ stressfs            (run all tests)
//     $ stressfs swap       (only the disk-backed swap test)
//     $ stressfs sched      (FCFS vs SSTF comparison)
//     $ stressfs raid       (RAID 0 / 1 / 5 correctness)
//     $ stressfs raid5fail  (RAID 5 reconstruction after disk failure)
//
// The test uses the PA4 system calls
//     setdisksched(policy)   setraidlevel(level)
//     getdiskstats(&ds)      setdiskonline(disk, online)
// plus the existing getvmstats() from PA3.

#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

#define PGSIZE 4096

static void
print_ds(const char *tag, struct diskstats *ds)
{
  printf("[%s] reads=%lu writes=%lu ops=%lu avg_lat=%lu heads=[%d %d %d %d] "
         "policy=%d raid=%d\n",
         tag,
         ds->disk_reads, ds->disk_writes, ds->num_ops, ds->avg_disk_latency,
         ds->head_pos[0], ds->head_pos[1], ds->head_pos[2], ds->head_pos[3],
         ds->sched_policy, ds->raid_level);
}

static void
print_vm(const char *tag, struct vmstats *vm)
{
  printf("[%s] pf=%d evicted=%d swin=%d swout=%d resident=%d\n",
         tag, vm->page_faults, vm->pages_evicted,
         vm->pages_swapped_in, vm->pages_swapped_out, vm->resident_pages);
}

// -------------------------------------------------------------------------
// Test 1: disk-backed swap round-trip
//
// Allocate enough user memory that the page allocator has to evict some
// resident pages.  Fill every page with a distinctive pattern, read the
// pages back, and verify they survived the swap-out / swap-in round trip.
// -------------------------------------------------------------------------
static int
test_swap(void)
{
  printf("\n=== test_swap: disk-backed swap round-trip ===\n");

  // PAGE_FRAMES == 512 in kernel/param.h.  Enough of those are already
  // consumed by kernel structures (kstacks, page tables, trapframes,
  // virtio queues, init, sh) that we have to allocate well over 500
  // user pages in a single process to guarantee that the page replacer
  // kicks in and evicts some of them to the simulated disks.
  int npages = 2000;
  int total  = npages * PGSIZE;

  struct vmstats v0, v1;
  struct diskstats d0, d1;
  getvmstats(getpid(), &v0);
  getdiskstats(&d0);
  print_vm("before", &v0);
  print_ds("before", &d0);

  char *base = sbrk(total);
  if(base == (char*)-1){
    printf("sbrk failed\n");
    return 1;
  }

  // Write a pattern so touching the page forces a real user-write / fault.
  for(int p = 0; p < npages; p++){
    char *pg = base + p * PGSIZE;
    for(int j = 0; j < PGSIZE; j += 64){
      pg[j] = (char)(p & 0xff);
      pg[j+1] = (char)((p >> 8) & 0xff);
    }
  }

  // Re-read every page.  Pages that were evicted must be faulted back
  // from the simulated disks.
  int errors = 0;
  for(int p = 0; p < npages; p++){
    char *pg = base + p * PGSIZE;
    for(int j = 0; j < PGSIZE; j += 64){
      if(pg[j] != (char)(p & 0xff) ||
         pg[j+1] != (char)((p >> 8) & 0xff)){
        errors++;
        if(errors < 5)
          printf("page %d offset %d mismatch: got %x,%x\n",
                 p, j, pg[j] & 0xff, pg[j+1] & 0xff);
      }
    }
  }

  getvmstats(getpid(), &v1);
  getdiskstats(&d1);
  print_vm("after", &v1);
  print_ds("after", &d1);

  printf("swap test: %d byte-level errors, %d swap-outs, %d swap-ins\n",
         errors,
         v1.pages_swapped_out - v0.pages_swapped_out,
         v1.pages_swapped_in  - v0.pages_swapped_in);

  return errors ? 1 : 0;
}

// -------------------------------------------------------------------------
// Test 2: FCFS vs SSTF
//
// The per-RAID-op path drains the queue after every submit, so during
// ordinary swap traffic the scheduler only ever sees a queue depth of one
// and SSTF can't reorder anything.  To actually exercise the scheduler
// we call diskbench(n), which queues 2*n requests on disk 0 in a
// zig-zag pattern (0, N-1, 1, N-2, ...) before draining them under the
// active policy.  FCFS will honour the zig-zag (huge seek distances),
// SSTF will serve each end of the disk contiguously (tiny seek
// distances), so the latencies should differ visibly.
// -------------------------------------------------------------------------
static int
test_sched(void)
{
  printf("\n=== test_sched: FCFS vs SSTF (bench) ===\n");

  setraidlevel(0);

  // 2*n disk ops per run; keep below SIM_DISK_BLOCKS/2 (=128).
  int n = 100;

  struct diskstats before, after;

  // ---- FCFS run ----
  setdisksched(0);
  getdiskstats(&before);
  diskbench(n);
  getdiskstats(&after);
  unsigned long fcfs_lat = after.total_latency - before.total_latency;
  unsigned long fcfs_ops = after.num_ops       - before.num_ops;
  printf("FCFS: ops=%lu total_latency=%lu avg=%lu\n",
         fcfs_ops, fcfs_lat,
         fcfs_ops ? fcfs_lat / fcfs_ops : 0UL);

  // ---- SSTF run ----
  setdisksched(1);
  getdiskstats(&before);
  diskbench(n);
  getdiskstats(&after);
  unsigned long sstf_lat = after.total_latency - before.total_latency;
  unsigned long sstf_ops = after.num_ops       - before.num_ops;
  printf("SSTF: ops=%lu total_latency=%lu avg=%lu\n",
         sstf_ops, sstf_lat,
         sstf_ops ? sstf_lat / sstf_ops : 0UL);

  printf("sched test: %s\n",
         sstf_lat <= fcfs_lat ? "SSTF <= FCFS (expected)" : "SSTF > FCFS (!)");
  return 0;
}

// -------------------------------------------------------------------------
// Test 3: RAID 0 / 1 / 5 correctness
//
// For each RAID level: allocate memory, write a pattern, evict pages by
// further allocations, read them back, and check the pattern.
// -------------------------------------------------------------------------
static int
run_raid_roundtrip(int level)
{
  const char *name = level == 0 ? "RAID0" : level == 1 ? "RAID1" : "RAID5";
  printf("\n--- %s round-trip ---\n", name);

  if(setraidlevel(level) < 0){
    printf("%s: setraidlevel failed\n", name);
    return 1;
  }
  setdisksched(0);

  // Need > PAGE_FRAMES worth of touched pages so swap kicks in.
  int npages = 1500;
  char *base = sbrk(npages * PGSIZE);
  if(base == (char*)-1){
    printf("%s: sbrk failed\n", name);
    return 1;
  }

  for(int p = 0; p < npages; p++){
    int *ip = (int*)(base + p * PGSIZE);
    for(int j = 0; j < PGSIZE / (int)sizeof(int); j++){
      ip[j] = p * 1000 + j;
    }
  }

  int errors = 0;
  for(int p = 0; p < npages; p++){
    int *ip = (int*)(base + p * PGSIZE);
    for(int j = 0; j < PGSIZE / (int)sizeof(int); j += 32){
      if(ip[j] != p * 1000 + j){
        errors++;
        if(errors < 3)
          printf("%s: page %d word %d got %d want %d\n",
                 name, p, j, ip[j], p * 1000 + j);
      }
    }
  }

  printf("%s: %d errors\n", name, errors);
  sbrk(-npages * PGSIZE);
  return errors ? 1 : 0;
}

static int
test_raid(void)
{
  printf("\n=== test_raid: correctness of RAID 0/1/5 ===\n");
  int fail = 0;
  fail += run_raid_roundtrip(0);
  fail += run_raid_roundtrip(1);
  fail += run_raid_roundtrip(5);
  return fail;
}

// -------------------------------------------------------------------------
// Test 4: RAID-5 reconstruction
//
// Write a pattern with RAID-5, take one disk offline, and verify reads
// still return the correct data via parity reconstruction.
// -------------------------------------------------------------------------
static int
test_raid5_fail(void)
{
  printf("\n=== test_raid5_fail: reconstruction after disk failure ===\n");

  setraidlevel(5);
  setdisksched(0);

  int npages = 200;
  char *base = sbrk(npages * PGSIZE);
  for(int p = 0; p < npages; p++){
    int *ip = (int*)(base + p * PGSIZE);
    for(int j = 0; j < PGSIZE / (int)sizeof(int); j++){
      ip[j] = p * 17 + j;
    }
  }

  // Force eviction of every page by allocating well over PAGE_FRAMES
  // more pages and touching each one, pushing the originals onto disk.
  int dummy = 450;
  char *pad = sbrk(dummy * PGSIZE);
  for(int p = 0; p < dummy; p++) pad[p * PGSIZE] = 1;

  // Release the padding BEFORE we take the disk offline.  Otherwise the
  // read loop below triggers new page faults, which in turn may force
  // fresh evictions that call raid_write while disk 2 is down -- and a
  // RAID-5 write that can't read every data disk can't safely update
  // parity, so those writes now fail and the original data is never
  // corrupted.  But we also want to avoid the write fully; with the
  // padding gone there's enough free frames to bring everything back
  // from swap without evicting anything.
  sbrk(-dummy * PGSIZE);

  // Take disk #2 offline.
  if(setdiskonline(2, 0) < 0){
    printf("setdiskonline failed\n");
    return 1;
  }

  int errors = 0;
  for(int p = 0; p < npages; p++){
    int *ip = (int*)(base + p * PGSIZE);
    for(int j = 0; j < PGSIZE / (int)sizeof(int); j += 64){
      if(ip[j] != p * 17 + j){
        errors++;
        if(errors < 3)
          printf("raid5fail: page %d word %d got %d want %d\n",
                 p, j, ip[j], p * 17 + j);
      }
    }
  }

  setdiskonline(2, 1);   // bring it back online
  sbrk(-npages * PGSIZE);

  printf("raid5fail: %d errors after faulting disk 2 offline\n", errors);
  return errors ? 1 : 0;
}

int
main(int argc, char *argv[])
{
  int do_swap   = 1;
  int do_sched  = 1;
  int do_raid   = 1;
  int do_raid5  = 1;

  if(argc > 1){
    do_swap = do_sched = do_raid = do_raid5 = 0;
    for(int i = 1; i < argc; i++){
      if(strcmp(argv[i], "swap") == 0)     do_swap = 1;
      else if(strcmp(argv[i], "sched") == 0) do_sched = 1;
      else if(strcmp(argv[i], "raid") == 0)  do_raid = 1;
      else if(strcmp(argv[i], "raid5fail") == 0) do_raid5 = 1;
      else if(strcmp(argv[i], "all") == 0)
        do_swap = do_sched = do_raid = do_raid5 = 1;
      else printf("unknown test: %s\n", argv[i]);
    }
  }

  printf("PA4 disk-swap / scheduler / RAID test driver\n");

  int fail = 0;
  if(do_swap)  fail += test_swap();
  if(do_sched) fail += test_sched();
  if(do_raid)  fail += test_raid();
  if(do_raid5) fail += test_raid5_fail();

  struct diskstats ds;
  getdiskstats(&ds);
  print_ds("final", &ds);

  if(fail)
    printf("FAILED: %d test(s) reported problems\n", fail);
  else
    printf("ALL TESTS OK\n");

  exit(fail);
}
