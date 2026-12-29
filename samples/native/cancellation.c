#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static pthread_cond_t started = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t mutex;
static int ready, cleaned, release_disabled, called, unlock_error, wait_error;
static pthread_cond_t *startup;

static void cleanup(void *unused) {
    ++called;
    unlock_error = pthread_mutex_unlock(&mutex);
    if (!unlock_error) ++cleaned;
}

static void *worker(void *arg) {
    int old;
    if (arg && pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old)) return (void *)1;
    pthread_mutex_lock(&mutex);
    pthread_cleanup_push(cleanup, NULL);
    ready = 1;
    pthread_cond_signal(startup);
    while (!release_disabled) {
        wait_error = pthread_cond_wait(&changed, &mutex);
        if (wait_error) break;
        pthread_testcancel();
    }
    if (arg) {
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &old);
        pthread_testcancel();
    }
    pthread_cleanup_pop(1);
    return NULL;
}

int main(int argc, char **argv) {
    const int rounds = argc > 1 ? atoi(argv[1]) : 1;
    if (rounds < 1 || rounds > 100000 || argc > 3 ||
        (argc == 3 && strcmp(argv[2], "split"))) return 8;
    startup = argc == 3 ? &started : &changed;
    pthread_mutexattr_t attr;
    if (pthread_mutexattr_init(&attr) || pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK) ||
        pthread_mutex_init(&mutex, &attr) || pthread_mutexattr_destroy(&attr)) return 7;
    int joined = 0;
    for (int i = 0; i < 2 * rounds; ++i) {
        int disabled = i & 1;
        pthread_t thread;
        void *result = NULL;
        if (pthread_mutex_lock(&mutex)) return 9;
        ready = release_disabled = called = wait_error = 0;
        unlock_error = -1;
        if (pthread_create(&thread, NULL, worker, disabled ? &joined : NULL)) return 1;
        while (!ready) if (pthread_cond_wait(startup, &mutex)) return 10;
        // Diagnostic only. libpthread-519 src/types_internal.h, LP64
        // pthread_cond_s.busy. Sample under the mutex before cancellation.
        pthread_mutex_t *busy = NULL;
        if (argc > 1) memcpy(&busy, (const char *)&changed + 16, sizeof(busy));
        if (pthread_cancel(thread)) return 2;
        if (disabled) {
            release_disabled = 1;
            pthread_cond_signal(&changed);
        }
        if (pthread_mutex_unlock(&mutex)) return 11;
        int error = pthread_join(thread, &result);
        if (error) return 3;
        if (result != PTHREAD_CANCELED || called != 1 || unlock_error || wait_error) {
            printf("round=%d disabled=%d canceled=%d cleanup_calls=%d unlock=%d wait=%d busy=%s\n",
                   i / 2, disabled, result == PTHREAD_CANCELED, called, unlock_error, wait_error,
                   argc == 1 ? "unknown" : busy == &mutex ? "mutex" : busy ? "other" : "null");
            return result != PTHREAD_CANCELED ? 3 : 6;
        }
        ++joined;
    }
    if (pthread_mutex_trylock(&mutex) || pthread_mutex_unlock(&mutex)) return 4;
    if (pthread_cond_destroy(&changed) || (startup == &started && pthread_cond_destroy(&started)) ||
        pthread_mutex_destroy(&mutex)) return 5;
    printf("cancel joined=%d cleanup=%d\n", joined, cleaned);
    return cleaned == 2 * rounds ? 0 : 6;
}
