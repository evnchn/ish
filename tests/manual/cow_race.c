/* Threads storing to different words of one copy-on-write page must all keep
 * their stores.  usage: cow_race MODE [rounds] [threads]
 *   hold    fork() before each round, child stays alive during the round
 *   exit    fork() before each round, child is already gone (page refcount 1)
 *   nofork  fresh MAP_PRIVATE file mapping each round, no fork()
 *   grow    first store to untouched stack pages, no fork() (max 30 rounds)
 */
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGES 64
#define PAGE 4096
static int nthreads = 4, rounds = 200;
static volatile unsigned *volatile mem;
static atomic_uint go, done;      /* no futexes; sched_yield() because on
                                   iSH a thread that only spins never lets go
                                   of mem->lock, and mmap() then hangs */
static volatile int quit;

static void *writer(void *arg) {
    unsigned id = (unsigned) (long) arg, seen = 0;
    for (;;) {
        while (atomic_load(&go) == seen) sched_yield();
        seen++;
        if (quit) return NULL;
        mem[(PAGES - 1 - (seen - 1) % PAGES) * (PAGE / 4) + id] = seen;
        atomic_fetch_add(&done, 1);
    }
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "hold";
    if (argc > 2) rounds = atoi(argv[2]);
    if (argc > 3) nthreads = atoi(argv[3]);
    int fd = -1, grow = !strcmp(mode, "grow"), hold = !strcmp(mode, "hold");
    int nofork = grow || !strcmp(mode, "nofork");
    char *stack = (char *) ((unsigned long) &fd & ~(PAGE - 1ul)) - 16 * PAGE;
    if (grow && rounds > 30) rounds = 30; /* stay inside the 8 MB stack limit */
    if (nofork) {
        fd = open("/tmp/cow.dat", O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0 || ftruncate(fd, PAGES * PAGE)) { perror("cow.dat"); return 2; }
    }
    pthread_t t[64];
    for (long i = 0; i < nthreads; i++)
        if (pthread_create(&t[i], NULL, writer, (void *) i)) { perror("thread"); return 2; }

    unsigned step = 0, lost = 0, stores = 0;
    for (int r = 0; r < rounds; r++) {
        if (grow) /* go down one page per step, so each page is new */
            mem = (void *) (stack -= PAGES * PAGE);
        else mem = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | (nofork ? 0 : MAP_ANONYMOUS), fd, 0);
        if (mem == MAP_FAILED) { perror("mmap"); return 2; }
        int p[2] = {-1, -1};
        pid_t pid = 0;
        if (!nofork) {
            memset((void *) mem, 0, PAGES * PAGE);
            if (pipe(p)) { perror("pipe"); return 2; }
            pid = fork();
            if (pid < 0) { perror("fork"); return 2; }
            if (pid == 0) {
                char c;
                close(p[1]);
                if (hold) read(p[0], &c, 1);
                _exit(0);
            }
            close(p[0]);
            if (!hold) waitpid(pid, NULL, 0);
        }
        for (int i = 0; i < PAGES; i++) {
            atomic_store(&done, 0);
            atomic_fetch_add(&go, 1);
            step++;
            while (atomic_load(&done) != (unsigned) nthreads) sched_yield();
            for (int id = 0; id < nthreads; id++, stores++)
                if (mem[(PAGES - 1 - i) * (PAGE / 4) + id] != step) lost++;
        }
        if (!nofork) { close(p[1]); if (hold) waitpid(pid, NULL, 0); }
        if (!grow) munmap((void *) mem, PAGES * PAGE);
    }
    quit = 1;
    atomic_fetch_add(&go, 1);
    for (int i = 0; i < nthreads; i++) pthread_join(t[i], NULL);
    printf("%s: %u of %u stores lost\n", mode, lost, stores);
    return lost != 0;
}
