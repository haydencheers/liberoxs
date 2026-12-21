#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <sched.h>
#include <pthread.h>
#include <signal.h>
static void h(int s) { (void)s; }
static uint64_t get(void) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }
static void set(uint64_t v) { __asm__ volatile("msr tpidr_el0, %0" :: "r"(v)); }
static void *spin(void *a) { (void)a; for (;;) { volatile double x = 0; for (int i = 0; i < 1000000; i++) x += i; } }
int main(void) {
	pthread_t t[16]; for (int i = 0; i < 16; i++) pthread_create(&t[i], 0, spin, 0);	/* force preemption */
	signal(SIGALRM, h); ualarm(1000, 1000);	/* and signals */
	long lost = 0, n = 0; uint64_t want = 0x5a5a5a5a12345678, seen = 0;
	set(want);
	for (int k = 0; k < 2000; k++) {
		for (volatile int i = 0; i < 200000; i++) ;
		if (k % 3 == 0) sched_yield(); if (k % 7 == 0) usleep(100);
		uint64_t v = get(); n++; if (v != want) { lost++; seen = v; set(want); }
	}
	printf("tpidr_el0 checked %ld times after switches, signals and sleeps: changed %ld times (last seen 0x%llx)\n", n, lost, (unsigned long long)seen);
	return 0;
}
