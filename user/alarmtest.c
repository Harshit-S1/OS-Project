#include "kernel/types.h"
#include "user/user.h"

volatile int count = 0;
volatile int in_handler = 0;
volatile int reentered = 0;

void
periodic(void)
{
  count++;
  sigreturn();
}

void
slow_handler(void)
{
  if(in_handler)
    reentered = 1;
  in_handler = 1;
  count++;

  // Burn CPU longer than the 1-tick alarm interval
  for(volatile int i = 0; i < 50000000; i++)
    ;

  in_handler = 0;
  sigreturn();
}

// checks for proper activation and de-activation of the alarms
void
test1(void)
{
  printf("test1: periodic alarm + disable\n");
  count = 0;
  sigalarm(2, periodic);

  for(volatile int i = 0; i < 500000000; i++) {
    if(count >= 5)
      break;
  }

  sigalarm(0, 0);
  int saved = count;

  for(volatile int i = 0; i < 100000000; i++)
    ;

  if(count < 5 || count != saved) {
    printf("test1 FAILED (count=%d, saved=%d)\n", count, saved);
    exit(1);
  }
  printf("test1 passed\n");
}

// checks for preservation of a0 during the calls
void
test2(void)
{
  printf("test2: register and a0 preservation\n");
  count = 0;
  sigalarm(1, periodic);

  // Hold known values in registers (including a0 via inline asm) while alarms fire
  uint64 a0_in = 0x123456789abcdef0ULL;
  uint64 a0_out = 0;

  for(int iter = 0; iter < 500000000 && count < 10; iter++) {
    asm volatile(
      "mv a0, %1\n"
      ".rept 32\n"
      "nop\n"
      ".endr\n"
      "mv %0, a0\n"
      : "=r"(a0_out)
      : "r"(a0_in)
      : "a0"
    );
    if(a0_out != a0_in) {
      sigalarm(0, 0);
      printf("test2 FAILED: a0 corrupted (%p != %p)\n", (void*)a0_out, (void*)a0_in);
      exit(1);
    }
  }
  
  sigalarm(0, 0);
  if(count < 2) {
    printf("test2 FAILED: too few alarms fired (%d)\n", count);
    exit(1);
  }
  printf("test2 passed (%d alarms)\n", count);
}

// tests if one handler lasts more than one cycle then the program should not leave execution in between and reenter the handler
void
test3(void)
{
  printf("test3: no re-entrant handler calls\n");
  count = 0;
  in_handler = 0;
  reentered = 0;

  sigalarm(1, slow_handler);
  for(volatile int i = 0; i < 500000000; i++) {
    if(count >= 3)
      break;
  }
  sigalarm(0, 0);

  if(reentered || count < 3) {
    printf("test3 FAILED (reentered=%d, count=%d)\n", reentered, count);
    exit(1);
  }
  printf("test3 passed\n");
}

int
main(int argc, char *argv[])
{
  test1();
  test2();
  test3();
  printf("ALL ALARM TESTS PASSED\n");
  exit(0);
}