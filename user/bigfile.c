#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"
#include "kernel/fcntl.h"
#include "kernel/fs.h"

int
main(void)
{
  char buf[BSIZE];
  int fd, i, blocks;

  fd = open("big.file", O_CREATE | O_WRONLY);
  if(fd < 0){
    printf("bigfile: cannot open big.file for writing\n");
    exit(1);
  }

  blocks = 0;
  while(1){
    *(int*)buf = blocks;
    int cc = write(fd, buf, sizeof(buf));
    if(cc <= 0)
      break;
    blocks++;
    if(blocks % 10000 == 0)
      printf("wrote %d blocks...\n", blocks);
  }
  printf("wrote %d blocks total\n", blocks);
  close(fd);

  if(blocks != 65803){
    printf("bigfile: FAIL expected 65803 blocks, got %d\n", blocks);
    exit(1);
  }

  fd = open("big.file", O_RDONLY);
  if(fd < 0){
    printf("bigfile: cannot re-open big.file for reading\n");
    exit(1);
  }
  for(i = 0; i < blocks; i++){
    if(read(fd, buf, sizeof(buf)) != sizeof(buf)){
      printf("bigfile: FAIL read failed at block %d\n", i);
      exit(1);
    }
    if(*(int*)buf != i){
      printf("bigfile: FAIL wrong data at block %d\n", i);
      exit(1);
    }
  }
  close(fd);

  if(unlink("big.file") < 0){
    printf("bigfile: FAIL unlink failed\n");
    exit(1);
  }
  printf("bigfile: PASS\n");
  exit(0);
}