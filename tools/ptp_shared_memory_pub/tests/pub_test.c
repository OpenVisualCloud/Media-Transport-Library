/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * main() of the tool in a child process, with a fake PHC and a fake KVM debugfs of two
 * VMs: no page that the tool stops to write may stay valid, because MTL in the VM takes
 * its PTP time from the page.
 */

#define _GNU_SOURCE
#include <sys/wait.h>

#include "../phc_read.h"

static bool fake_phc_open(struct phc* p, const char* ifname, double ns_per_tsc);
static bool fake_phc_sample(const struct phc* p, double ns_per_tsc,
                            struct tsc_clock* out);
#define phc_open fake_phc_open
#define phc_sample fake_phc_sample
#define KVM_DEBUGFS "kvm"
#define QEMU_PID_DIR "qemu"
#define main pub_main
#include "../mtl_ptp_shared_memory_pub.c"
#undef main

#define PAGES "pages"

static int fails;
static int phc_reads;

static void expect(bool ok, const char* what) {
  printf("%s: %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) fails++;
}

/* the interface names the behavior: "none" has no PHC, "dies" loses it, "gaps" fails
 * each second read */
static bool fake_phc_open(struct phc* p, const char* ifname, double ns_per_tsc) {
  (void)ns_per_tsc;
  p->fd = -1;
  p->method = PHC_METHOD_GETTIME;
  snprintf(p->dev, sizeof(p->dev), "%s", ifname);
  return strcmp(ifname, "none") != 0;
}

static bool fake_phc_sample(const struct phc* p, double ns_per_tsc,
                            struct tsc_clock* out) {
  (void)ns_per_tsc;
  int n = ++phc_reads;
  if (!strcmp(p->dev, "dies") && n > 20) return false;
  if (!strcmp(p->dev, "gaps") && n > 1 && n % 2) return false;
  return clock_tsc_sample(CLOCK_MONOTONIC_RAW, out);
}

static void write_text(const char* path, const char* text) {
  FILE* f = fopen(path, "w");
  if (!f || fputs(text, f) < 0 || fclose(f)) exit(2);
}

static void make_vm(int vmid) {
  char path[128], text[32];
  snprintf(path, sizeof(path), QEMU_PID_DIR "/%d.pid", vmid);
  snprintf(text, sizeof(text), "%d\n", vmid);
  write_text(path, text);
  snprintf(path, sizeof(path), KVM_DEBUGFS "/%d-10", vmid);
  mkdir(path, 0700);
  strcat(path, "/vcpu0");
  mkdir(path, 0700);
  strcat(path, "/tsc-offset");
  write_text(path, "-1000\n");
}

static uint64_t page_magic(int vmid) {
  char path[64];
  uint64_t magic = 0;
  snprintf(path, sizeof(path), PAGES "/vm%d", vmid);
  int fd = open(path, O_RDONLY);
  if (fd < 0) return 0;
  if (pread(fd, &magic, sizeof(magic), 0) != (ssize_t)sizeof(magic)) magic = 0;
  close(fd);
  return magic;
}

static bool wait_page(int vmid) {
  for (int i = 0; i < 500; i++) {
    if (page_magic(vmid) == MT_PTP_SHARED_MEMORY_MAGIC) return true;
    usleep(10000);
  }
  return false;
}

static pid_t start(const char* ifname) {
  (void)fflush(stdout);
  pid_t pid = fork();
  if (pid) return pid;
  char* argv[] = {(char*)"pub",  (char*)"-i", (char*)"10", (char*)"-p", (char*)PAGES,
                  (char*)ifname, (char*)"91", (char*)"92", NULL};
  exit(pub_main(8, argv));
}

/* the exit code; -1 for no exit in 10 s, -2 for a signal */
static int stop(pid_t pid, int sig) {
  int st;
  if (sig) kill(pid, sig);
  for (int i = 0; i < 1000; i++) {
    if (waitpid(pid, &st, WNOHANG) == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -2;
    usleep(10000);
  }
  kill(pid, SIGKILL);
  waitpid(pid, &st, 0);
  return -1;
}

int main(void) {
  char dir[] = "/tmp/mtl_ptp_pub_test.XXXXXX";
  if (!mkdtemp(dir) || chdir(dir)) return 1;
  mkdir(QEMU_PID_DIR, 0700);
  mkdir(KVM_DEBUGFS, 0700);
  mkdir(PAGES, 0700);
  make_vm(91);
  make_vm(92);

  const int sigs[] = {SIGTERM, SIGINT, SIGHUP, SIGQUIT};
  for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
    pid_t pid = start("good");
    expect(wait_page(91) && wait_page(92), "each VM gets a valid page");
    expect(stop(pid, sigs[i]) == 0, "a stop signal ends the tool with 0");
    expect(!page_magic(91) && !page_magic(92), "no page is valid after a stop");
  }

  pid_t pid = start("dies");
  expect(wait_page(91), "a page is valid before the PHC goes away");
  expect(stop(pid, 0) == 1, "the tool exits with 1 when each PHC read fails");
  expect(!page_magic(91) && !page_magic(92), "no page is valid after that exit");

  pid = start("gaps");
  expect(wait_page(91), "a page is valid with some failed PHC reads");
  usleep(1500000);
  expect(kill(pid, 0) == 0 && waitpid(pid, NULL, WNOHANG) == 0 && page_magic(91),
         "some failed PHC reads do not stop the tool");
  stop(pid, SIGTERM);

  /* a tool that a SIGKILL stopped leaves its page */
  pid = start("good");
  expect(wait_page(91), "a page is valid before SIGKILL");
  stop(pid, SIGKILL);
  expect(page_magic(91) != 0, "SIGKILL leaves the page");
  expect(stop(start("none"), 0) == 1, "an interface with no PHC gives 1");
  expect(!page_magic(91), "a start with no PHC clears the page of the killed tool");

  unlink(PAGES "/vm91");
  expect(!symlink("/dev/null", PAGES "/vm91"), "make a page file that is refused");
  pid = start("good");
  expect(wait_page(92), "the other VM gets its page");
  expect(stop(pid, SIGTERM) == 0, "the tool runs with one refused page file");

  unlink(PAGES "/vm92");
  expect(!symlink("/dev/null", PAGES "/vm92"), "refuse the second page file too");
  expect(stop(start("good"), 0) == 1, "the tool exits with 1 when it has no page");

  expect(!chmod(PAGES, 0777), "make the page directory writable for each user");
  unlink(PAGES "/vm91");
  expect(stop(start("good"), 0) == 1, "such a directory is refused");
  expect(access(PAGES "/vm91", F_OK) != 0, "and gets no page file");

  char cmd[64];
  snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
  if (chdir("/") || system(cmd)) return 1;
  return fails ? 1 : 0;
}
