#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"
#include "kernel/fcntl.h"

int
main(void)
{
  int fd;
  char buf[16];

  // 1. Basic symlink to a file created after symlink
  if(symlink("/testsymlink_a", "/testsymlink_b") != 0){
    printf("FAIL: symlink creation failed\n");
    exit(1);
  }
  // Opening dangling symlink must fail
  if(open("/testsymlink_b", O_RDONLY) >= 0){
    printf("FAIL: opened dangling symlink\n");
    exit(1);
  }
  // Create target file and write through symlink
  fd = open("/testsymlink_a", O_CREATE | O_RDWR);
  write(fd, "hello", 6);
  close(fd);

  fd = open("/testsymlink_b", O_RDONLY);
  if(fd < 0 || read(fd, buf, 6) != 6 || strcmp(buf, "hello") != 0){
    printf("FAIL: read through symlink failed\n");
    exit(1);
  }
  close(fd);

  // 2. Chained symlink (c -> b -> a)
  if(symlink("/testsymlink_b", "/testsymlink_c") != 0){
    printf("FAIL: chained symlink creation failed\n");
    exit(1);
  }
  fd = open("/testsymlink_c", O_RDONLY);
  if(fd < 0 || read(fd, buf, 6) != 6 || strcmp(buf, "hello") != 0){
    printf("FAIL: chained symlink read failed\n");
    exit(1);
  }
  close(fd);

  // 3. O_NOFOLLOW opens the symlink inode itself
  fd = open("/testsymlink_b", O_RDONLY | O_NOFOLLOW);
  struct stat st;
  if(fd < 0 || fstat(fd, &st) < 0 || st.type != T_SYMLINK){
    printf("FAIL: O_NOFOLLOW did not open symlink\n");
    exit(1);
  }
  close(fd);

  // 4. Cycle detection (x -> y -> x)
  symlink("/testsymlink_y", "/testsymlink_x");
  symlink("/testsymlink_x", "/testsymlink_y");
  if(open("/testsymlink_x", O_RDONLY) >= 0){
    printf("FAIL: symlink cycle did not fail\n");
    exit(1);
  }

  // Cleanup
  unlink("/testsymlink_a");
  unlink("/testsymlink_b");
  unlink("/testsymlink_c");
  unlink("/testsymlink_x");
  unlink("/testsymlink_y");

  printf("symlinktest: PASS\n");
  exit(0);
}