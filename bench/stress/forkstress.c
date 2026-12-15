// Fork while the background mesher runs: churn threads free/alloc to keep
// passes coming; the main thread forks repeatedly, children allocate and exit.
//   gcc -O2 -pthread -o forkstress bench/stress/forkstress.c
//   MESH_BACKGROUND_MESH=1 MESH_PERIOD_MS=1 LD_PRELOAD=build/lib/libmesh.so ./forkstress 200
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define N 200000
static volatile int stop = 0;
static void *churn(void *arg) {
  unsigned seed = (unsigned)(size_t)arg;
  char **p = calloc(N, sizeof(char *));
  while (!stop) {
    for (int i = 0; i < N; i++) {
      int k = rand_r(&seed) % N;
      free(p[k]);
      p[k] = malloc(16 + rand_r(&seed) % 500);
      if (p[k])
        p[k][0] = 1;
    }
    for (int i = 0; i < N; i += 2) {  // fragment
      free(p[i]);
      p[i] = NULL;
    }
  }
  for (int i = 0; i < N; i++)
    free(p[i]);
  free(p);
  return NULL;
}
int main(int argc, char **argv) {
  int forks = argc > 1 ? atoi(argv[1]) : 200;
  pthread_t t[3];
  for (int i = 0; i < 3; i++)
    pthread_create(&t[i], NULL, churn, (void *)(size_t)(i + 1));
  for (int f = 0; f < forks; f++) {
    pid_t pid = fork();
    if (pid == 0) {
      char *x[1000];
      for (int i = 0; i < 1000; i++) {
        x[i] = malloc(64);
        memset(x[i], 7, 64);
      }
      for (int i = 0; i < 1000; i++)
        free(x[i]);
      _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
      fprintf(stderr, "child %d failed: %d\n", f, st);
      return 1;
    }
    struct timespec ts = {0, 2000000};
    nanosleep(&ts, NULL);
  }
  stop = 1;
  for (int i = 0; i < 3; i++)
    pthread_join(t[i], NULL);
  printf("ok: %d forks\n", forks);
  return 0;
}
