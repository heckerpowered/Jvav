#include <pthread.h>
#include <stdlib.h>

struct worker {
    int (*run)(int);
    int index;
    int result;
};

static void *start(void *p) {
    struct worker *worker = p;
    worker->result = worker->run(worker->index);
    return NULL;
}

int launch(int (*run)(int)) {
    pthread_t threads[4];
    struct worker workers[4];
    for (int i = 0; i < 4; ++i) {
        workers[i] = (struct worker){run, i, -1};
        if (pthread_create(&threads[i], NULL, start, &workers[i]) != 0) abort();
    }
    for (int i = 0; i < 4; ++i) if (pthread_join(threads[i], NULL) != 0) abort();
    for (int i = 0; i < 4; ++i) if (workers[i].result) return workers[i].result;
    return 0;
}
