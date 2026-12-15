#define T_DIR    1 // Directory
#define T_FILE   2 // File
#define T_DEVICE 3 // Device

struct stat {
  int dev;     // File system's disk device
  uint ino;    // Inode number
  short type;  // Type of file
  short nlink; // Number of links to file
  uint64 size; // Size of file in bytes
};

struct swapstat {
  int nframes;  // user frames in use
  int nslots;   // swap slots in use
  int nswapin;  // pages swapped in since boot
  int nswapout; // pages swapped out since boot
};
