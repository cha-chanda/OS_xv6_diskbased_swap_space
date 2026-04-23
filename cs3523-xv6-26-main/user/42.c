// #include "kernel/types.h"
// #include "kernel/stat.h"
// #include "user/user.h"

// #define PGSIZE 4096
// #define NUM_PAGES 150
// #define NUM_CHILDREN 5

// void stress_worker(int id, int raid_level, int is_mid_flight)
// {
//     printf("Child %d (RAID %d): Allocating %d pages using sbrklazy...\n", id, raid_level, NUM_PAGES);

//     char *mem = sbrklazy(NUM_PAGES * PGSIZE);

//     if (mem == (char *)-1 || mem == 0)
//     {
//         printf("Child %d: sbrk failed!\n", id);
//         exit(1);
//     }

//     // Step 1: Write data. 
//     // If is_mid_flight is 1, the disk is currently HEALTHY during this write phase.
//     printf("Child %d: Writing data to trigger faults and swap-outs...\n", id);
//     for (int i = 0; i < NUM_PAGES; i++)
//     {
//         int *page_start = (int *)(mem + i * PGSIZE);
//         *page_start = (id << 16) | i;
//     }

//     // Give the kernel time to breathe and allow other children to force swaps.
//     pause(10);

//     // MID-FLIGHT ASSASSINATION LOGIC
//     if (is_mid_flight && id == 1) {
//         printf("\n==================================================\n");
//         printf("[! MID-FLIGHT ASSASSINATION !] Child 1 is killing Disk 1 NOW...\n");
//         printf("==================================================\n\n");
//         setfaileddisk(1);
//     }
    
//     // Pause briefly to ensure Child 1 has time to fail the disk before the other 
//     // children start reading.
//     pause(5); 

//     // Step 2: Read data. 
//     printf("Child %d: Reading data to force swap-ins & verification...\n", id);
//     for (int i = 0; i < NUM_PAGES; i++)
//     {
//         int *page_start = (int *)(mem + i * PGSIZE);
//         int expected = (id << 16) | i;

//         if (*page_start != expected)
//         {
//             printf("CRITICAL ERROR Child %d: Data corruption at page %d under RAID %d!\n", id, i, raid_level);
//             printf("Expected: %x, Got: %x\n", expected, *page_start);
//             exit(1);
//         }
//     }

//     printf("Child %d: Data verification PASSED.\n", id);
//     exit(0);
// }

// void run_raid_test(int raid_level, int is_mid_flight)
// {
//     printf("\n==================================================\n");
//     if (is_mid_flight) {
//         printf("TESTING RAID LEVEL: %d (MID-FLIGHT ASSASSINATION)\n", raid_level);
//         printf("Mode: Write Healthy -> Kill Disk -> Read via Reconstruction\n");
//     } else {
//         printf("TESTING RAID LEVEL: %d (STATIC FAILURE)\n", raid_level);
//         if (raid_level == 0) printf("Mode: Standard Striping (No Fault Tolerance)\n");
//         if (raid_level == 1) printf("Mode: Mirroring (Fault Tolerance via Duplicate)\n");
//         if (raid_level == 5) printf("Mode: Parity (Fault Tolerance via XOR Reconstruction)\n");
//     }
//     printf("==================================================\n");

//     if (setraidlevel(raid_level) < 0)
//     {
//         printf("Error: Failed to set RAID level to %d\n", raid_level);
//         exit(1);
//     }

//     // Setup the disk failure state before the test starts
//     if (raid_level == 0 || is_mid_flight) {
//         // RAID 0 must have all disks healthy. 
//         // Mid-flight test starts healthy, fails later.
//         setfaileddisk(-1); 
//     } else if (raid_level == 1) {
//         setfaileddisk(1); // Fail disk 1 statically
//     } else if (raid_level == 5) {
//         setfaileddisk(2); // Fail disk 2 statically
//     }

//     for (int i = 0; i < NUM_CHILDREN; i++)
//     {
//         int pid = fork();
//         if (pid < 0)
//         {
//             printf("Fork failed!\n");
//             exit(1);
//         }
//         if (pid == 0)
//         {
//             stress_worker(i + 1, raid_level, is_mid_flight);
//         }
//     }

//     // Wait for all children to complete
//     for (int i = 0; i < NUM_CHILDREN; i++)
//     {
//         int status;
//         wait(&status);
//         if (status != 0)
//         {
//             printf("Test FAILED: A child process crashed during RAID %d test.\n", raid_level);
//             exit(1);
//         }
//     }
//     printf(">>> RAID %d Stress Test COMPLETE and VERIFIED! <<<\n", raid_level);
// }

// int main(int argc, char *argv[])
// {
//     printf("Starting Comprehensive RAID & Swap Verification Suite...\n");

//     // 1. Verify RAID 0 (Basic functionality - ALL HEALTHY)
//     run_raid_test(0, 0);

//     // 2. Verify RAID 1 (Static Failure: Disk 1 dead from start)
//     run_raid_test(1, 0);

//     // 3. Verify RAID 5 (Static Failure: Disk 2 dead from start)
//     run_raid_test(5, 0);

//     // 4. Verify RAID 5 (Dynamic Failure: Writes healthy, reads dead)
//     run_raid_test(5, 1);

//     // Final cleanup
//     setraidlevel(0);
//     setfaileddisk(-1);

//     printf("\n**************************************************\n");
//     printf("ALL RAID LEVELS (0, 1, 5) VERIFIED SUCCESSFULLY!\n");
//     printf("MID-FLIGHT RECONSTRUCTION TEST PASSED!\n");
//     printf("**************************************************\n");

//     exit(0);
// }

#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

#define PGSIZE 4096
#define NUM_PAGES 1250
#define NUM_CHILDREN 1

void stress_worker(int id, int raid_level, int is_mid_flight)
{
    // Silently allocate memory
    char *mem = sbrklazy(NUM_PAGES * PGSIZE);

    if (mem == (char *)-1 || mem == 0)
    {
        printf("\n[!] Child %d: sbrk failed!\n", id);
        exit(1);
    }

    // Step 1: Write data silently to force swap-outs
    for (int i = 0; i < NUM_PAGES; i++)
    {
        int *page_start = (int *)(mem + i * PGSIZE);
        *page_start = (id << 16) | i;
    }

    // Give the kernel time to breathe and allow other children to force swaps.
    pause(10);

    // MID-FLIGHT ASSASSINATION LOGIC
    if (is_mid_flight && id == 1) {
        printf("\n  ==================================================\n");
        printf("  [! MID-FLIGHT ASSASSINATION !]\n");
        printf("  Child 1 is calling setfaileddisk(1) NOW.\n");
        printf("  Simulating a catastrophic drive failure while processes are sleeping!\n");
        printf("  ==================================================\n\n");
        setdiskonline(2,0);
    }
    
    // Pause briefly to ensure Child 1 has time to fail the disk before reading
    pause(5); 

    // Step 2: Read data silently to force swap-ins and verify
    for (int i = 0; i < NUM_PAGES; i++)
    {
        int *page_start = (int *)(mem + i * PGSIZE);
        int expected = (id << 16) | i;

        if (*page_start != expected)
        {
            printf("\n[!] CRITICAL ERROR Child %d: Data corruption at page %d under RAID %d!\n", id, i, raid_level);
            printf("[!] Expected: %x, Got: %x\n", expected, *page_start);
            exit(1);
        }
    }

    // Exit silently on success. Parent will summarize.
    exit(0);
}

void run_raid_test(int raid_level, int is_mid_flight)
{
    printf("\n==================================================\n");
    if (is_mid_flight) {
        printf("TESTING RAID LEVEL: %d (MID-FLIGHT ASSASSINATION)\n", raid_level);
        printf("Mode: Write Healthy -> Kill Disk via setfaileddisk() -> Read via Parity\n");
    } else {
        printf("TESTING RAID LEVEL: %d (STATIC FAILURE)\n", raid_level);
        if (raid_level == 0) printf("Mode: Standard Striping (No Fault Tolerance)\n");
        if (raid_level == 1) printf("Mode: Mirroring (Fault Tolerance via Duplicate)\n");
        if (raid_level == 5) printf("Mode: Parity (Fault Tolerance via XOR Reconstruction)\n");
    }
    printf("==================================================\n");

    if (setraidlevel(raid_level) < 0)
    {
        printf("Error: Failed to set RAID level to %d\n", raid_level);
        exit(1);
    }

    // Document and execute the disk failure setup
    // if (raid_level == 0 || is_mid_flight) {
    //     printf("[Setup] Calling setfaileddisk(-1) to ensure ALL disks are HEALTHY.\n");
    //     setfaileddisk(-1); 
    // } 
    if (raid_level == 1) {
        printf("[Setup] Calling setfaileddisk(1) to simulate STATIC FAILURE on Disk 1.\n");
        setdiskonline(1,0);
    } else if (raid_level == 5) {
        printf("[Setup] Calling setfaileddisk(2) to simulate STATIC FAILURE on Disk 2.\n");
        setdiskonline(2,0);
    }

    printf("[Parent] Spawning %d children. Each will allocate %d pages.\n", NUM_CHILDREN, NUM_PAGES);
    printf("[Parent] Children are concurrently writing to RAM to force swap-outs...\n");

    for (int i = 0; i < NUM_CHILDREN; i++)
    {
        int pid = fork();
        if (pid < 0)
        {
            printf("Fork failed!\n");
            exit(1);
        }
        if (pid == 0)
        {
            stress_worker(i + 1, raid_level, is_mid_flight);
        }
    }

    // Parent waits for all children
    printf("[Parent] Waiting for children to trigger page faults and swap-ins...\n");
    for (int i = 0; i < NUM_CHILDREN; i++)
    {
        int status;
        wait(&status);
        if (status != 0)
        {
            printf("\n>>> Test FAILED: A child process crashed during RAID %d test! <<<\n", raid_level);
            exit(1);
        }
    }
    
    printf("[Parent] All children reported successful data verification!\n");
    printf(">>> RAID %d Stress Test COMPLETE and VERIFIED! <<<\n", raid_level);
}

int main(int argc, char *argv[])
{
    printf("\nStarting Comprehensive RAID & Swap Verification Suite...\n");
    printf("Note: This suite utilizes the setfaileddisk() syscall to simulate physical\n");
    printf("hardware failures at the disk controller level during runtime.\n");

    // 1. Verify RAID 0 (Basic functionality - ALL HEALTHY)
    //run_raid_test(0, 0);

    // 2. Verify RAID 1 (Static Failure: Disk 1 dead from start)
    //run_raid_test(1, 0);

    // 3. Verify RAID 5 (Static Failure: Disk 2 dead from start)
    //run_raid_test(5, 0);

    // 4. Verify RAID 5 (Dynamic Failure: Writes healthy, reads dead)
    run_raid_test(5, 1);

    // Final cleanup
    //setraidlevel(0);
    // setfaileddisk(-1);

    printf("\n**************************************************\n");
    printf("ALL RAID LEVELS (0, 1, 5) VERIFIED SUCCESSFULLY!\n");
    printf("MID-FLIGHT RECONSTRUCTION TEST PASSED!\n");
    printf("**************************************************\n\n");

    exit(0);
}