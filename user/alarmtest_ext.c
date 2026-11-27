#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

// Globals modified inside alarm handlers must be volatile
// so the compiler does not cache them in registers.
static volatile int count1 = 0;
static volatile int count2 = 0;
static volatile int in_handler = 0;
static volatile int reentered = 0;
static volatile int forked_in_handler = 0;
static volatile int child_pid_from_handler = -1;
static volatile int lazy_ok = 0;

// Spin in user mode for roughly `n` timer ticks.
static void
spin_ticks(int n)
{
  int start = uptime();
  volatile uint64 sink = 0;
  while (uptime() - start < n) {
    for (int i = 0; i < 500000; i++)
      sink += i;
  }
}

// Helper: run a test function inside an isolated child process.
static void
run_test(char *name, void (*fn)(void))
{
  printf("test %s: ", name);
  int pid = fork();
  if (pid < 0) {
    printf("FAIL (fork failed)\n");
    exit(1);
  }
  if (pid == 0) {
    fn();
    exit(0);
  }
  int status = 0;
  wait(&status);
  if (status != 0) {
    printf("FAIL (exit status %d)\n", status);
    exit(1);
  }
  printf("PASS\n");
}

// Handlers 

static void
h_count1(void)
{
  count1++;
  sigreturn();
}

static void
h_count2(void)
{
  count2++;
  sigreturn();
}

static void
h_fail_if_called(void)
{
  printf("FAIL (stale handler fired after exec!)\n");
  exit(99);
}

static void
h_oneshot(void)
{
  count1++;
  sigalarm(0, 0); // Disable future alarms from inside the handler
  sigreturn();
}

static void
h_slow(void)
{
  in_handler++;
  if (in_handler > 1)
    reentered = 1;
  spin_ticks(5); // Take longer than the 1-tick interval
  in_handler--;
  count1++;
  sigreturn();
}

static void
h_busy_regs(void)
{
  // Do real work and syscalls so the handler overwrites CPU registers
  int p = getpid();
  volatile int x = p * 7 + 13;
  volatile int y = x * 3 - 5;
  volatile int z = (x ^ y) + uptime();
  if (z == -999999)
    printf("%d\n", z);
  count1++;
  sigreturn();
}

static void
h_fork_inside(void)
{
  if (!forked_in_handler) {
    forked_in_handler = 1;
    int pid = fork();
    if (pid == 0) {
      // Child should NOT inherit alarm_active == 1 or parent's alarm
      if (sigreturn() != -1) {
        printf("child sigreturn succeeded unexpectedly\n");
        exit(1);
      }
      count2 = 0;
      if (sigalarm(1, h_count2) != 0)
        exit(1);
      spin_ticks(8);
      sigalarm(0, 0);
      if (count2 < 2) {
        printf("child own alarm did not fire (%d)\n", count2);
        exit(1);
      }
      exit(0);
    }
    child_pid_from_handler = pid;
  }
  count1++;
  sigreturn();
}

// Test Cases 

static void
test_invalid_args(void)
{
  // Negative interval must fail
  if (sigalarm(-1, h_count1) != -1)
    exit(1);

  // Arm a valid alarm, then pass bad args; existing alarm must stay intact
  count1 = 0;
  if (sigalarm(1, h_count1) != 0)
    exit(1);
  if (sigalarm(-5, h_count2) != -1)
    exit(1);

  spin_ticks(6);
  // Disabling with interval == 0 and non-NULL handler should also succeed
  if (sigalarm(0, h_count1) != 0)
    exit(1);
  if (count1 < 2)
    exit(1);
}

// calling sigreturn outside a handler should return -1 and not crash
static void
test_spurious_sigreturn(void)
{
  // Calling sigreturn() before any alarm has fired must fail safely
  if (sigreturn() != -1)
    exit(1);

  // Fire a real alarm, let it finish, then call sigreturn() again outside handler
  count1 = 0;
  sigalarm(1, h_count1);
  spin_ticks(5);
  sigalarm(0, 0);
  if (count1 < 1)
    exit(1);

  if (sigreturn() != -1)
    exit(1);
}

// exec should clear the old alarm so the new binary doesn't jump to a stale handler
static void
test_exec_reset(void)
{
  // Arm a handler that fails the test if it ever runs, then exec ourselves
  if (sigalarm(1, h_fail_if_called) != 0)
    exit(1);
  char *argv[] = { "alarmtest_ext", "--exec-child", 0 };
  exec("alarmtest_ext", argv);
  // exec should not return
  exit(1);
}

// forked children shouldn't inherit the parent's alarm or active handler state
static void
test_fork_isolation(void)
{
  // Part A: fork while alarm is armed
  count1 = 0;
  sigalarm(1, h_count1);
  int pid = fork();
  if (pid < 0)
    exit(1);
  if (pid == 0) {
    count1 = 0;
    spin_ticks(12);
    if (count1 != 0) {
      printf("child inherited parent's alarm (count=%d)\n", count1);
      exit(1);
    }
    exit(0);
  }
  int status = 0;
  wait(&status);
  sigalarm(0, 0);
  if (status != 0)
    exit(1);

  // Part B: fork from inside an active alarm handler
  count1 = 0;
  forked_in_handler = 0;
  child_pid_from_handler = -1;
  sigalarm(1, h_fork_inside);
  spin_ticks(8);
  sigalarm(0, 0);
  if (!forked_in_handler || child_pid_from_handler < 0)
    exit(1);
  wait(&status);
  if (status != 0)
    exit(1);
}

// handler can disable itself for one-shot behavior and be re-armed later
static void
test_oneshot_and_rearm(void)
{
  count1 = 0;
  sigalarm(1, h_oneshot);
  spin_ticks(15);
  if (count1 != 1) {
    printf("expected count1==1, got %d\n", count1);
    exit(1);
  }

  // Re-arm with a second handler and verify it fires normally
  count2 = 0;
  sigalarm(1, h_count2);
  spin_ticks(8);
  sigalarm(0, 0);
  if (count2 < 2) {
    printf("re-armed handler did not fire (%d)\n", count2);
    exit(1);
  }
}

// calling sigalarm again mid-countdown should reset the tick counter to 0
static void
test_reconfigure_reset_ticks(void)
{
  count1 = 0;
  count2 = 0;
  sigalarm(15, h_count1);
  spin_ticks(7); // Halfway through countdown
  int t0 = uptime(); // uptime returns the number of ticks elapsed since boot
  sigalarm(15, h_count2); // Must reset alarm_ticks to 0

  while (count2 == 0) {
    spin_ticks(1);
    if (uptime() - t0 > 60) {
      printf("timed out waiting for h_count2\n");
      exit(1);
    }
  }
  int elapsed = uptime() - t0;
  sigalarm(0, 0);

  if (count1 != 0) {
    printf("old handler fired unexpectedly\n");
    exit(1);
  }
  // Should take ~15 ticks from reconfigure, not ~8
  if (elapsed < 12) { // here 12 used because there can be a little difference between tick counter of different cores
    printf("countdown was not reset (elapsed=%d)\n", elapsed);
    exit(1);
  }
}

// alarm shouldn't fire again while the current handler is still running
static void
test_slow_handler_reentrancy(void)
{
  count1 = 0;
  in_handler = 0;
  reentered = 0;
  sigalarm(1, h_slow);
  while (count1 < 3) {
    spin_ticks(1);
  }
  sigalarm(0, 0);
  if (reentered) {
    printf("handler was re-entered while active!\n");
    exit(1);
  }
}

// sigreturn should restore all registers after the handler overwrites them
static void
test_register_preservation(void)
{
  count1 = 0;
  sigalarm(1, h_busy_regs);

  // Keep many local variables live across multiple alarm interruptions
  uint64 v0 = 1, v1 = 2, v2 = 3, v3 = 4;
  uint64 v4 = 5, v5 = 6, v6 = 7, v7 = 8;
  int iters = 0;

  while (count1 < 5) {
    v0 += 1; v1 += 2; v2 += 3; v3 += 4;
    v4 += 5; v5 += 6; v6 += 7; v7 += 8;
    iters++;
  }
  sigalarm(0, 0);

  if (v0 != 1 + (uint64)iters * 1 ||
      v1 != 2 + (uint64)iters * 2 ||
      v2 != 3 + (uint64)iters * 3 ||
      v3 != 4 + (uint64)iters * 4 ||
      v4 != 5 + (uint64)iters * 5 ||
      v5 != 6 + (uint64)iters * 6 ||
      v6 != 7 + (uint64)iters * 7 ||
      v7 != 8 + (uint64)iters * 8) {
    printf("register/state corruption detected!\n");
    exit(1);
  }
}

// ticks spent sleeping in the kernel shouldn't trigger the alarm
static void
test_sleep_no_fire(void)
{
  count1 = 0;
  sigalarm(2, h_count1);
  pause(15); // Process sleeps in kernel; should not consume user CPU ticks
  sigalarm(0, 0);
  if (count1 != 0) {
    printf("alarm fired while sleeping (count=%d)\n", count1);
    exit(1);
  }
}

// invalid handler address should kill only the child, not panic the kernel
static void
test_bad_handler_addr(void)
{
  int pid = fork();
  if (pid < 0)
    exit(1);
  if (pid == 0) {
    // Unmapped address: CPU must fault and kill only this child
    sigalarm(1, (void (*)())0xdeadbeef);
    spin_ticks(15);
    exit(0); // Should never reach here
  }
  int status = 0;
  wait(&status);
  if (status == 0) {
    printf("child with invalid handler address did not crash\n");
    exit(1);
  }
}

// multiple processes with different intervals shouldn't interfere with each other
static void
test_multicore_isolation(void)
{
  int intervals[4] = { 1, 1, 4, 0 };
  int pids[4];

  for (int i = 0; i < 4; i++) {
    pids[i] = fork();
    if (pids[i] < 0)
      exit(1);
    if (pids[i] == 0) {
      count1 = 0;
      if (intervals[i] > 0)
        sigalarm(intervals[i], h_count1);
      spin_ticks(20);
      sigalarm(0, 0);

      if (intervals[i] == 0 && count1 != 0)
        exit(1);
      if (intervals[i] == 1 && count1 < 5)
        exit(1);
      if (intervals[i] == 4 && (count1 < 1 || count1 > 10))
        exit(1);
      exit(0);
    }
  }

  for (int i = 0; i < 4; i++) {
    int status = 0;
    wait(&status);
    if (status != 0)
      exit(1);
  }
}

int
main(int argc, char *argv[])
{
  // Special entry point used by test_exec_reset
  if (argc == 2 && strcmp(argv[1], "--exec-child") == 0) {
    spin_ticks(10);
    exit(0);
  }

  printf(" alarmtest_ext starting \n");
  run_test("invalid_args", test_invalid_args);
  run_test("spurious_sigreturn", test_spurious_sigreturn);
  run_test("exec_reset", test_exec_reset);
  run_test("fork_isolation", test_fork_isolation);
  run_test("oneshot_and_rearm", test_oneshot_and_rearm);
  run_test("reconfigure_reset_ticks", test_reconfigure_reset_ticks);
  run_test("slow_handler_reentrancy", test_slow_handler_reentrancy);
  run_test("register_preservation", test_register_preservation);
  run_test("sleep_no_fire", test_sleep_no_fire);
  run_test("bad_handler_addr", test_bad_handler_addr);
  run_test("multicore_isolation", test_multicore_isolation);
  printf(" ALL alarmtest_ext TESTS PASSED \n");
  exit(0);
}