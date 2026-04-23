//
// driver for qemu's virtio disk device.
// uses qemu's mmio interface to virtio.
//
// qemu ... -drive file=fs.img,if=none,format=raw,id=x0 -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"
#include "virtio.h"
#include "proc.h"
#include "vm.h"

// the address of virtio mmio register r.
#define R(r) ((volatile uint32 *)(VIRTIO0 + (r)))

static struct disk {
  // a set (not a ring) of DMA descriptors, with which the
  // driver tells the device where to read and write individual
  // disk operations. there are NUM descriptors.
  // most commands consist of a "chain" (a linked list) of a couple of
  // these descriptors.
  struct virtq_desc *desc;

  // a ring in which the driver writes descriptor numbers
  // that the driver would like the device to process.  it only
  // includes the head descriptor of each chain. the ring has
  // NUM elements.
  struct virtq_avail *avail;

  // a ring in which the device writes descriptor numbers that
  // the device has finished processing (just the head of each chain).
  // there are NUM used ring entries.
  struct virtq_used *used;

  // our own book-keeping.
  char free[NUM];  // is a descriptor free?
  uint16 used_idx; // we've looked this far in used[2..NUM].

  // track info about in-flight operations,
  // for use when completion interrupt arrives.
  // indexed by first descriptor index of chain.
  struct {
    struct buf *b;
    char status;
  } info[NUM];

  // disk command headers.
  // one-for-one with descriptors, for convenience.
  struct virtio_blk_req ops[NUM];
  
  struct spinlock vdisk_lock;
  
} disk;

void
virtio_disk_init(void)
{
  uint32 status = 0;

  initlock(&disk.vdisk_lock, "virtio_disk");

  if(*R(VIRTIO_MMIO_MAGIC_VALUE) != 0x74726976 ||
     *R(VIRTIO_MMIO_VERSION) != 2 ||
     *R(VIRTIO_MMIO_DEVICE_ID) != 2 ||
     *R(VIRTIO_MMIO_VENDOR_ID) != 0x554d4551){
    panic("could not find virtio disk");
  }
  
  // reset device
  *R(VIRTIO_MMIO_STATUS) = status;

  // set ACKNOWLEDGE status bit
  status |= VIRTIO_CONFIG_S_ACKNOWLEDGE;
  *R(VIRTIO_MMIO_STATUS) = status;

  // set DRIVER status bit
  status |= VIRTIO_CONFIG_S_DRIVER;
  *R(VIRTIO_MMIO_STATUS) = status;

  // negotiate features
  uint64 features = *R(VIRTIO_MMIO_DEVICE_FEATURES);
  features &= ~(1 << VIRTIO_BLK_F_RO);
  features &= ~(1 << VIRTIO_BLK_F_SCSI);
  features &= ~(1 << VIRTIO_BLK_F_CONFIG_WCE);
  features &= ~(1 << VIRTIO_BLK_F_MQ);
  features &= ~(1 << VIRTIO_F_ANY_LAYOUT);
  features &= ~(1 << VIRTIO_RING_F_EVENT_IDX);
  features &= ~(1 << VIRTIO_RING_F_INDIRECT_DESC);
  *R(VIRTIO_MMIO_DRIVER_FEATURES) = features;

  // tell device that feature negotiation is complete.
  status |= VIRTIO_CONFIG_S_FEATURES_OK;
  *R(VIRTIO_MMIO_STATUS) = status;

  // re-read status to ensure FEATURES_OK is set.
  status = *R(VIRTIO_MMIO_STATUS);
  if(!(status & VIRTIO_CONFIG_S_FEATURES_OK))
    panic("virtio disk FEATURES_OK unset");

  // initialize queue 0.
  *R(VIRTIO_MMIO_QUEUE_SEL) = 0;

  // ensure queue 0 is not in use.
  if(*R(VIRTIO_MMIO_QUEUE_READY))
    panic("virtio disk should not be ready");

  // check maximum queue size.
  uint32 max = *R(VIRTIO_MMIO_QUEUE_NUM_MAX);
  if(max == 0)
    panic("virtio disk has no queue 0");
  if(max < NUM)
    panic("virtio disk max queue too short");

  // allocate and zero queue memory.
  disk.desc = kalloc();
  disk.avail = kalloc();
  disk.used = kalloc();
  if(!disk.desc || !disk.avail || !disk.used)
    panic("virtio disk kalloc");
  memset(disk.desc, 0, PGSIZE);
  memset(disk.avail, 0, PGSIZE);
  memset(disk.used, 0, PGSIZE);

  // set queue size.
  *R(VIRTIO_MMIO_QUEUE_NUM) = NUM;

  // write physical addresses.
  *R(VIRTIO_MMIO_QUEUE_DESC_LOW) = (uint64)disk.desc;
  *R(VIRTIO_MMIO_QUEUE_DESC_HIGH) = (uint64)disk.desc >> 32;
  *R(VIRTIO_MMIO_DRIVER_DESC_LOW) = (uint64)disk.avail;
  *R(VIRTIO_MMIO_DRIVER_DESC_HIGH) = (uint64)disk.avail >> 32;
  *R(VIRTIO_MMIO_DEVICE_DESC_LOW) = (uint64)disk.used;
  *R(VIRTIO_MMIO_DEVICE_DESC_HIGH) = (uint64)disk.used >> 32;

  // queue is ready.
  *R(VIRTIO_MMIO_QUEUE_READY) = 0x1;

  // all NUM descriptors start out unused.
  for(int i = 0; i < NUM; i++)
    disk.free[i] = 1;

  // tell device we're completely ready.
  status |= VIRTIO_CONFIG_S_DRIVER_OK;
  *R(VIRTIO_MMIO_STATUS) = status;

  // plic.c and trap.c arrange for interrupts from VIRTIO0_IRQ.
}

// find a free descriptor, mark it non-free, return its index.
static int
alloc_desc()
{
  for(int i = 0; i < NUM; i++){
    if(disk.free[i]){
      disk.free[i] = 0;
      return i;
    }
  }
  return -1;
}

// mark a descriptor as free.
static void
free_desc(int i)
{
  if(i >= NUM)
    panic("free_desc 1");
  if(disk.free[i])
    panic("free_desc 2");
  disk.desc[i].addr = 0;
  disk.desc[i].len = 0;
  disk.desc[i].flags = 0;
  disk.desc[i].next = 0;
  disk.free[i] = 1;
  wakeup(&disk.free[0]);
}

// free a chain of descriptors.
static void
free_chain(int i)
{
  while(1){
    int flag = disk.desc[i].flags;
    int nxt = disk.desc[i].next;
    free_desc(i);
    if(flag & VRING_DESC_F_NEXT)
      i = nxt;
    else
      break;
  }
}

// allocate three descriptors (they need not be contiguous).
// disk transfers always use three descriptors.
static int
alloc3_desc(int *idx)
{
  for(int i = 0; i < 3; i++){
    idx[i] = alloc_desc();
    if(idx[i] < 0){
      for(int j = 0; j < i; j++)
        free_desc(idx[j]);
      return -1;
    }
  }
  return 0;
}

void
virtio_disk_rw(struct buf *b, int write)
{
  uint64 sector = b->blockno * (BSIZE / 512);

  acquire(&disk.vdisk_lock);

  // the spec's Section 5.2 says that legacy block operations use
  // three descriptors: one for type/reserved/sector, one for the
  // data, one for a 1-byte status result.

  // allocate the three descriptors.
  int idx[3];
  while(1){
    if(alloc3_desc(idx) == 0) {
      break;
    }
    sleep(&disk.free[0], &disk.vdisk_lock);
  }

  // format the three descriptors.
  // qemu's virtio-blk.c reads them.

  struct virtio_blk_req *buf0 = &disk.ops[idx[0]];

  if(write)
    buf0->type = VIRTIO_BLK_T_OUT; // write the disk
  else
    buf0->type = VIRTIO_BLK_T_IN; // read the disk
  buf0->reserved = 0;
  buf0->sector = sector;

  disk.desc[idx[0]].addr = (uint64) buf0;
  disk.desc[idx[0]].len = sizeof(struct virtio_blk_req);
  disk.desc[idx[0]].flags = VRING_DESC_F_NEXT;
  disk.desc[idx[0]].next = idx[1];

  disk.desc[idx[1]].addr = (uint64) b->data;
  disk.desc[idx[1]].len = BSIZE;
  if(write)
    disk.desc[idx[1]].flags = 0; // device reads b->data
  else
    disk.desc[idx[1]].flags = VRING_DESC_F_WRITE; // device writes b->data
  disk.desc[idx[1]].flags |= VRING_DESC_F_NEXT;
  disk.desc[idx[1]].next = idx[2];

  disk.info[idx[0]].status = 0xff; // device writes 0 on success
  disk.desc[idx[2]].addr = (uint64) &disk.info[idx[0]].status;
  disk.desc[idx[2]].len = 1;
  disk.desc[idx[2]].flags = VRING_DESC_F_WRITE; // device writes the status
  disk.desc[idx[2]].next = 0;

  // record struct buf for virtio_disk_intr().
  b->disk = 1;
  disk.info[idx[0]].b = b;

  // tell the device the first index in our chain of descriptors.
  disk.avail->ring[disk.avail->idx % NUM] = idx[0];

  __sync_synchronize();

  // tell the device another avail ring entry is available.
  disk.avail->idx += 1; // not % NUM ...

  __sync_synchronize();

  *R(VIRTIO_MMIO_QUEUE_NOTIFY) = 0; // value is queue number

  // Wait for virtio_disk_intr() to say request has finished.
  while(b->disk == 1) {
    sleep(b, &disk.vdisk_lock);
  }

  disk.info[idx[0]].b = 0;
  free_chain(idx[0]);

  release(&disk.vdisk_lock);
}

void
virtio_disk_intr()
{
  acquire(&disk.vdisk_lock);

  // the device won't raise another interrupt until we tell it
  // we've seen this interrupt, which the following line does.
  // this may race with the device writing new entries to
  // the "used" ring, in which case we may process the new
  // completion entries in this interrupt, and have nothing to do
  // in the next interrupt, which is harmless.
  *R(VIRTIO_MMIO_INTERRUPT_ACK) = *R(VIRTIO_MMIO_INTERRUPT_STATUS) & 0x3;

  __sync_synchronize();

  // the device increments disk.used->idx when it
  // adds an entry to the used ring.

  while(disk.used_idx != disk.used->idx){
    __sync_synchronize();
    int id = disk.used->ring[disk.used_idx % NUM].id;

    if(disk.info[id].status != 0)
      panic("virtio_disk_intr status");

    struct buf *b = disk.info[id].b;
    b->disk = 0;   // disk is done with buf
    wakeup(b);

    disk.used_idx += 1;
  }

  release(&disk.vdisk_lock);
}

// ---------------------------------------------------------------------------
// PA4: RAID-backed simulated swap disk + disk scheduler
// ---------------------------------------------------------------------------
//
// The assignment requires 4 simulated disks used exclusively as swap backing
// store, so rather than touching the virtio driver or carving out raw blocks
// on fs.img we model the four disks with in-kernel byte arrays.  All swap
// traffic passes through the queue+scheduler below, making the behaviour
// (ordering, latency, RAID parity, etc.) directly observable.
// ---------------------------------------------------------------------------

struct disk_manager_t disk_mgr;
struct spinlock disk_lock;

static uint64 abs64(long x){ return x < 0 ? (uint64)(-x) : (uint64)x; }

void
diskmgr_init(void)
{
  initlock(&disk_lock, "disk_mgr");

  acquire(&disk_lock);

  // Simulated disks.
  for(int d = 0; d < NSWAPDISKS; d++){
    disk_mgr.disks[d].online = 1;
    disk_mgr.disks[d].head_pos = 0;
    for(int b = 0; b < SIM_DISK_BLOCKS; b++){
      memset(disk_mgr.disks[d].blocks[b], 0, PGSIZE);
    }
  }

  // Free list of request slots.
  for(int i = 0; i < NDISKREQ; i++){
    disk_mgr.reqs[i].is_used = 0;
    disk_mgr.reqs[i].next = (i == NDISKREQ-1) ? -1 : i+1;
  }
  disk_mgr.free_head    = 0;
  disk_mgr.pending_head = -1;

  // Default policy/RAID.
  disk_mgr.sched_policy = DISK_SCHED_FCFS;
  disk_mgr.raid_level   = RAID_LEVEL_0;

  disk_mgr.disk_reads   = 0;
  disk_mgr.disk_writes  = 0;
  disk_mgr.total_latency = 0;
  disk_mgr.num_ops       = 0;

  release(&disk_lock);
}

// allocate a request slot.  Called with disk_lock held.
static int
alloc_req(void)
{
  int i = disk_mgr.free_head;
  if(i < 0)
    return -1;
  disk_mgr.free_head = disk_mgr.reqs[i].next;
  disk_mgr.reqs[i].is_used = 1;
  disk_mgr.reqs[i].next = -1;
  return i;
}

// free a request slot.  Called with disk_lock held.
static void
free_req(int i)
{
  disk_mgr.reqs[i].is_used = 0;
  disk_mgr.reqs[i].next = disk_mgr.free_head;
  disk_mgr.free_head = i;
}

// enqueue a request at the tail of the pending list.  Lock held.
static void
enqueue_pending(int idx)
{
  disk_mgr.reqs[idx].next = -1;
  if(disk_mgr.pending_head < 0){
    disk_mgr.pending_head = idx;
    return;
  }
  int cur = disk_mgr.pending_head;
  while(disk_mgr.reqs[cur].next != -1)
    cur = disk_mgr.reqs[cur].next;
  disk_mgr.reqs[cur].next = idx;
}

// pick the next request to service according to the current policy.  Lock held.
// Returns request index or -1 if queue is empty.
// Priority-aware: prefer requests from processes with lower p->level (higher
// priority).  Among requests of equal priority, apply FCFS or SSTF.
static int
pick_next(void)
{
  if(disk_mgr.pending_head < 0)
    return -1;

  // Find the minimum priority among pending requests.
  int best_prio = 0x7fffffff;
  for(int i = disk_mgr.pending_head; i != -1; i = disk_mgr.reqs[i].next){
    if(disk_mgr.reqs[i].priority < best_prio)
      best_prio = disk_mgr.reqs[i].priority;
  }

  if(disk_mgr.sched_policy == DISK_SCHED_FCFS){
    // first request of best_prio in FIFO order
    int prev = -1;
    int cur = disk_mgr.pending_head;
    while(cur != -1){
      if(disk_mgr.reqs[cur].priority == best_prio)
        break;
      prev = cur;
      cur = disk_mgr.reqs[cur].next;
    }
    // unlink cur
    if(prev == -1) disk_mgr.pending_head = disk_mgr.reqs[cur].next;
    else           disk_mgr.reqs[prev].next = disk_mgr.reqs[cur].next;
    return cur;
  }

  // DISK_SCHED_SSTF: among the best_prio requests, choose the one
  // whose target block minimises the seek distance on its disk.
  int best = -1;
  uint64 best_dist = 0;
  for(int i = disk_mgr.pending_head; i != -1; i = disk_mgr.reqs[i].next){
    if(disk_mgr.reqs[i].priority != best_prio)
      continue;
    int d = disk_mgr.reqs[i].disk_id;
    uint64 dist = abs64((long)disk_mgr.disks[d].head_pos -
                        (long)disk_mgr.reqs[i].block_no);
    if(best == -1 || dist < best_dist){
      best = i;
      best_dist = dist;
    }
  }
  // unlink best
  int prev = -1;
  int cur = disk_mgr.pending_head;
  while(cur != -1 && cur != best){
    prev = cur;
    cur = disk_mgr.reqs[cur].next;
  }
  if(prev == -1) disk_mgr.pending_head = disk_mgr.reqs[cur].next;
  else           disk_mgr.reqs[prev].next = disk_mgr.reqs[cur].next;
  return best;
}

// Perform the actual simulated disk I/O and update stats.  Lock held.
static void
exec_req(int idx)
{
  struct disk_request *r = &disk_mgr.reqs[idx];
  struct sim_disk     *d = &disk_mgr.disks[r->disk_id];

  if(r->block_no < 0 || r->block_no >= SIM_DISK_BLOCKS)
    panic("exec_req: block out of range");

  // latency = |current - target| + C
  uint64 lat = abs64((long)d->head_pos - (long)r->block_no) + DISK_LATENCY_C;
  r->latency = lat;

  if(d->online){
    if(r->is_write){
      memmove(d->blocks[r->block_no], r->buf, PGSIZE);
    } else {
      memmove(r->buf, d->blocks[r->block_no], PGSIZE);
    }
  } else {
    // Offline disk: buffer is untouched. Caller (RAID layer) must recover.
  }

  d->head_pos = r->block_no;

  if(r->is_write) disk_mgr.disk_writes++;
  else            disk_mgr.disk_reads++;
  disk_mgr.total_latency += lat;
  disk_mgr.num_ops++;
  r->done = 1;
}

// Submit a single request.  Data is copied synchronously into/out of `buf`
// when the queue drains.  Not executed immediately: the caller then calls
// disk_process_all() so the scheduler can reorder pending requests.
// Lock held by caller.
static int
disk_submit_locked(int is_write, int disk_id, int block_no, char *buf,
                   int pid, int priority)
{
  if(disk_id < 0 || disk_id >= NSWAPDISKS) return -1;
  if(block_no < 0 || block_no >= SIM_DISK_BLOCKS) return -1;

  int idx = alloc_req();
  if(idx < 0) return -1;

  struct disk_request *r = &disk_mgr.reqs[idx];
  r->is_write = is_write;
  r->disk_id  = disk_id;
  r->block_no = block_no;
  r->buf      = buf;
  r->pid      = pid;
  r->priority = priority;
  r->done     = 0;
  r->latency  = 0;

  enqueue_pending(idx);
  return idx;
}

// Drain all pending requests according to the current policy.
// Lock held.
static void
disk_process_all_locked(void)
{
  while(disk_mgr.pending_head >= 0){
    int idx = pick_next();
    if(idx < 0) break;
    exec_req(idx);
    free_req(idx);
  }
}

// Public wrappers -----------------------------------------------------------

int
disk_submit(int is_write, int disk_id, int block_no, char *buf,
            int pid, int priority)
{
  acquire(&disk_lock);
  int r = disk_submit_locked(is_write, disk_id, block_no, buf, pid, priority);
  release(&disk_lock);
  return r;
}

void
disk_process_all(void)
{
  acquire(&disk_lock);
  disk_process_all_locked();
  release(&disk_lock);
}

int
set_disk_sched(int policy)
{
  if(policy != DISK_SCHED_FCFS && policy != DISK_SCHED_SSTF)
    return -1;
  acquire(&disk_lock);
  disk_mgr.sched_policy = policy;
  release(&disk_lock);
  return 0;
}

int
set_raid_level(int level)
{
  if(level != RAID_LEVEL_0 && level != RAID_LEVEL_1 && level != RAID_LEVEL_5)
    return -1;
  acquire(&disk_lock);
  disk_mgr.raid_level = level;
  release(&disk_lock);
  return 0;
}

int
set_disk_online(int disk_id, int online)
{
  if(disk_id < 0 || disk_id >= NSWAPDISKS) return -1;
  acquire(&disk_lock);
  disk_mgr.disks[disk_id].online = online ? 1 : 0;
  release(&disk_lock);
  return 0;
}

void
get_disk_stats(struct diskstats *s)
{
  acquire(&disk_lock);
  s->disk_reads    = disk_mgr.disk_reads;
  s->disk_writes   = disk_mgr.disk_writes;
  s->total_latency = disk_mgr.total_latency;
  s->num_ops       = disk_mgr.num_ops;
  s->avg_disk_latency = disk_mgr.num_ops > 0
                        ? (disk_mgr.total_latency / disk_mgr.num_ops)
                        : 0;
  for(int d = 0; d < NSWAPDISKS; d++)
    s->head_pos[d] = disk_mgr.disks[d].head_pos;
  s->sched_policy = disk_mgr.sched_policy;
  s->raid_level   = disk_mgr.raid_level;
  release(&disk_lock);
}

// ---------------------------------------------------------------------------
// RAID mapping
// ---------------------------------------------------------------------------

// RAID-0: stripe across N disks, one block per disk per stripe.
static void
raid0_locate(int logical, int *out_disk, int *out_block)
{
  *out_disk  = logical % NSWAPDISKS;
  *out_block = logical / NSWAPDISKS;
}

// RAID-1 (really RAID-10 with NSWAPDISKS==4): disks are split into
// NSWAPDISKS/2 mirror pairs.  Pair p occupies disks (2*p, 2*p+1) and
// stores its data at physical block = logical / (NSWAPDISKS/2).
// This avoids the physical-block collisions the old "primary=logical%N,
// mirror=(logical+1)%N" scheme produced (e.g. logical 0 and logical 3
// both writing disk 0 block 0).
static void
raid1_locate(int logical, int *out_primary_disk, int *out_mirror_disk,
             int *out_block)
{
  int npairs = NSWAPDISKS / 2;
  int pair   = logical % npairs;
  *out_primary_disk = pair * 2;
  *out_mirror_disk  = pair * 2 + 1;
  *out_block        = logical / npairs;
}

// RAID-5: stripe s holds (N-1) data blocks + 1 parity block, where
// parity_disk = s % N.  Data disks are the other N-1 disks in sorted order.
static void
raid5_locate(int logical,
             int *out_data_disk, int *out_parity_disk, int *out_block)
{
  int stripe = logical / (NSWAPDISKS - 1);
  int pos    = logical % (NSWAPDISKS - 1);
  int parity = stripe % NSWAPDISKS;

  // Data disks are all disks != parity, in ascending order.
  int data_disks[NSWAPDISKS - 1];
  int k = 0;
  for(int d = 0; d < NSWAPDISKS; d++){
    if(d != parity)
      data_disks[k++] = d;
  }
  *out_data_disk   = data_disks[pos];
  *out_parity_disk = parity;
  *out_block       = stripe;
}

static void
xor_into(char *dst, const char *src)
{
  for(int i = 0; i < PGSIZE; i++)
    dst[i] ^= src[i];
}

// Priority derived from the calling process: lower p->level == higher pri.
static int
caller_priority(void)
{
  struct proc *p = myproc();
  if(!p) return NMLFQ;          // kernel context: lowest priority
  return p->level;
}

static int
caller_pid(void)
{
  struct proc *p = myproc();
  return p ? p->pid : 0;
}

// Scratch page buffers for parity reconstruction.  They live in the disk
// manager so no additional allocations are needed at runtime.
static char raid_scratch[NSWAPDISKS][PGSIZE];

// Write a logical swap block to the RAID array.  The page data is copied
// into the simulated disks.  Multiple requests are queued and then drained.
int
raid_write(int logical, char *buf)
{
  if(logical < 0 || logical >= SWAP_PAGES) return -1;

  int pid  = caller_pid();
  int prio = caller_priority();

  acquire(&disk_lock);

  if(disk_mgr.raid_level == RAID_LEVEL_0){
    int d, b;
    raid0_locate(logical, &d, &b);
    if(disk_submit_locked(1, d, b, buf, pid, prio) < 0) goto fail;
    disk_process_all_locked();
  }
  else if(disk_mgr.raid_level == RAID_LEVEL_1){
    int d1, d2, b;
    raid1_locate(logical, &d1, &d2, &b);
    if(disk_submit_locked(1, d1, b, buf, pid, prio) < 0) goto fail;
    if(disk_submit_locked(1, d2, b, buf, pid, prio) < 0) goto fail;
    disk_process_all_locked();
  }
  // else { // RAID 5
  //   int dd, pd, b;
  //   raid5_locate(logical, &dd, &pd, &b);

  //   // If any data disk (the target or any stripe sibling) is offline we
  //   // cannot correctly update parity.  Refuse the write so the caller
  //   // (swap_out) rolls back cleanly and we don't corrupt the stripe by
  //   // computing parity against stale scratch buffers.
  //   for(int d = 0; d < NSWAPDISKS; d++){
  //     if(d == pd) continue;
  //     if(!disk_mgr.disks[d].online) goto fail;
  //   }

  //   // 1) Read the remaining data blocks of the same stripe into scratch.
  //   for(int d = 0; d < NSWAPDISKS; d++){
  //     if(d == dd || d == pd) continue;
  //     if(disk_submit_locked(0, d, b, raid_scratch[d], pid, prio) < 0) goto fail;
  //   }
  //   // 2) Write the new data block.
  //   if(disk_submit_locked(1, dd, b, buf, pid, prio) < 0) goto fail;
  //   disk_process_all_locked();

  //   // 3) Compute parity = buf XOR (other data blocks).
  //   memmove(raid_scratch[pd], buf, PGSIZE);
  //   for(int d = 0; d < NSWAPDISKS; d++){
  //     if(d == dd || d == pd) continue;
  //     xor_into(raid_scratch[pd], raid_scratch[d]);
  //   }

  //   // 4) Write parity.
  //   if(disk_submit_locked(1, pd, b, raid_scratch[pd], pid, prio) < 0) goto fail;
  //   disk_process_all_locked();
  // }
  else { // RAID 5
    int dd, pd, b;
    raid5_locate(logical, &dd, &pd, &b);

    // Determine if the array is degraded
    int dead_disk = -1;
    for(int d = 0; d < NSWAPDISKS; d++){
      if(!disk_mgr.disks[d].online){
        if(dead_disk != -1) goto fail; // Double fault: RAID 5 cannot survive
        dead_disk = d;
      }
    }

    if (dead_disk == pd) {
      // CASE 1: Parity disk is offline.
      // Degraded write: Just write the data to the target data disk.
      if(disk_submit_locked(1, dd, b, buf, pid, prio) < 0) goto fail;
      disk_process_all_locked();
    }
    else if (dead_disk == dd) {
      // CASE 2: Target data disk is offline.
      // Degraded write: Update parity so the data can be reconstructed later.
      for(int d = 0; d < NSWAPDISKS; d++){
        if(d == dd || d == pd) continue;
        if(disk_submit_locked(0, d, b, raid_scratch[d], pid, prio) < 0) goto fail;
      }
      disk_process_all_locked();

      // Compute parity: Parity = buf ^ (XOR of all other data blocks)
      memmove(raid_scratch[pd], buf, PGSIZE);
      for(int d = 0; d < NSWAPDISKS; d++){
        if(d == dd || d == pd) continue;
        xor_into(raid_scratch[pd], raid_scratch[d]);
      }

      // Write the new parity
      if(disk_submit_locked(1, pd, b, raid_scratch[pd], pid, prio) < 0) goto fail;
      disk_process_all_locked();
    }
    else {
      // CASE 3: Target data and Parity are both online.
      // (Handles both perfectly healthy array AND dead sibling disk).
      // Use Read-Modify-Write to avoid reading potentially dead siblings.
      
      // Read old data and old parity
      if(disk_submit_locked(0, dd, b, raid_scratch[dd], pid, prio) < 0) goto fail;
      if(disk_submit_locked(0, pd, b, raid_scratch[pd], pid, prio) < 0) goto fail;
      disk_process_all_locked();

      // Compute new parity: new_parity = old_parity ^ old_data ^ new_data
      xor_into(raid_scratch[pd], raid_scratch[dd]); 
      xor_into(raid_scratch[pd], buf);

      // Write new data and new parity
      if(disk_submit_locked(1, dd, b, buf, pid, prio) < 0) goto fail;
      if(disk_submit_locked(1, pd, b, raid_scratch[pd], pid, prio) < 0) goto fail;
      disk_process_all_locked();
    }
  }

  release(&disk_lock);
  return 0;

fail:
  // Drop everything still pending in the case of allocation failure.
  while(disk_mgr.pending_head >= 0){
    int idx = disk_mgr.pending_head;
    disk_mgr.pending_head = disk_mgr.reqs[idx].next;
    free_req(idx);
  }
  release(&disk_lock);
  return -1;
}

// Read a logical swap block from the RAID array into buf.  RAID-5 will
// reconstruct data from parity when a data disk is offline.
int
raid_read(int logical, char *buf)
{
  if(logical < 0 || logical >= SWAP_PAGES) return -1;

  int pid  = caller_pid();
  int prio = caller_priority();

  acquire(&disk_lock);

  if(disk_mgr.raid_level == RAID_LEVEL_0){
    int d, b;
    raid0_locate(logical, &d, &b);
    if(!disk_mgr.disks[d].online) { release(&disk_lock); return -1; }
    if(disk_submit_locked(0, d, b, buf, pid, prio) < 0) { release(&disk_lock); return -1; }
    disk_process_all_locked();
  }
  else if(disk_mgr.raid_level == RAID_LEVEL_1){
    int d1, d2, b;
    raid1_locate(logical, &d1, &d2, &b);
    int d = disk_mgr.disks[d1].online ? d1 :
            (disk_mgr.disks[d2].online ? d2 : -1);
    if(d < 0) { release(&disk_lock); return -1; }
    if(disk_submit_locked(0, d, b, buf, pid, prio) < 0) { release(&disk_lock); return -1; }
    disk_process_all_locked();
  }
  else { // RAID 5
    int dd, pd, b;
    raid5_locate(logical, &dd, &pd, &b);

    if(disk_mgr.disks[dd].online){
      if(disk_submit_locked(0, dd, b, buf, pid, prio) < 0) { release(&disk_lock); return -1; }
      disk_process_all_locked();
    } else {
      // Reconstruct: buf = parity XOR (all other online data blocks).
      // Read parity.
      if(disk_submit_locked(0, pd, b, raid_scratch[pd], pid, prio) < 0) { release(&disk_lock); return -1; }
      for(int d = 0; d < NSWAPDISKS; d++){
        if(d == dd || d == pd) continue;
        if(!disk_mgr.disks[d].online){
          release(&disk_lock);
          return -1; // more than one failure
        }
        if(disk_submit_locked(0, d, b, raid_scratch[d], pid, prio) < 0){
          release(&disk_lock);
          return -1;
        }
      }
      disk_process_all_locked();

      memmove(buf, raid_scratch[pd], PGSIZE);
      for(int d = 0; d < NSWAPDISKS; d++){
        if(d == dd || d == pd) continue;
        xor_into(buf, raid_scratch[d]);
      }
    }
  }

  release(&disk_lock);
  return 0;
}

// ---------------------------------------------------------------------------
// disk_bench: drive enough requests at disk 0 that the scheduler sees a
// non-trivial pending queue, then drain under the current policy.  The
// per-RAID-op path drains after every submit, so by itself it's dominated
// by a queue depth of 1 and SSTF looks no better than FCFS.  This helper
// queues 2*n requests in a zig-zag pattern (0, N-1, 1, N-2, ...) so SSTF
// has something to reorder, then lets the scheduler drain them.
// ---------------------------------------------------------------------------
int
disk_bench(int n)
{
  if(n <= 0) n = 1;
  if(n > SIM_DISK_BLOCKS / 2) n = SIM_DISK_BLOCKS / 2;

  int pid  = caller_pid();
  int prio = caller_priority();

  acquire(&disk_lock);
  for(int i = 0; i < n; i++){
    int lo = i;
    int hi = SIM_DISK_BLOCKS - 1 - i;
    if(disk_submit_locked(0, 0, lo, raid_scratch[0], pid, prio) < 0) break;
    if(disk_submit_locked(0, 0, hi, raid_scratch[0], pid, prio) < 0) break;
  }
  disk_process_all_locked();
  release(&disk_lock);
  return 0;
}

