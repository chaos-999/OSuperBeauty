#pragma once

#define NPROC 512                  // maximum number of processes
#define NCPU 8                     // maximum number of CPUs
#define NOFILE 256                 // open files per process (lat_ctx needs 192 pipe fds)
#define NFILE 512                  // open files per system
#define NINODE 1024                // maximum number of active i-nodes
#define NDEV 10                    // maximum major device number
#define ROOTDEV 1                  // device number of file system root disk
#define MAXARG 32                  // max exec arguments
#define MAXENV 24                   // max exec environment
#define MAXOPBLOCKS 20             // max # of blocks any FS op writes
#define LOGSIZE (MAXOPBLOCKS * 3)  // max data blocks in on-disk log
#define NBUF (MAXOPBLOCKS * 3)     // size of disk block cache
#define FSSIZE 2000                // size of file system in blocks
#define MAXPATH 260                // maximum file path name
#define VFS_MAX_FS 4               // VFS 中最多的fs个数
#define NVMA 6144                  // maximum VMA regions per process (2500 pthread stacks x2 after mprotect split)
#define SHM_MAX_SEGS 64            // SysV shm segments (small static table, no shrinking)