/*
 * Signal mask of threads created with qemu_thread_create()
 *
 * Copyright (C) 2026 The Android Open Source Project
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/thread.h"

static void *read_signal_mask(void *opaque)
{
    sigset_t *mask = opaque;

    g_assert_cmpint(pthread_sigmask(SIG_SETMASK, NULL, mask), ==, 0);
    return NULL;
}

static void signal_mask_of_new_thread(sigset_t *mask)
{
    QemuThread thread;

    sigemptyset(mask);
    qemu_thread_create(&thread, "sigmask", read_signal_mask, mask,
                       QEMU_THREAD_JOINABLE);
    qemu_thread_join(&thread);
}

/*
 * A fault on a thread that blocks its signal ends the process without
 * running the signal handler, so a crash reporter never sees it.
 */
static void test_fault_signals_not_blocked(void)
{
    sigset_t mask;

    signal_mask_of_new_thread(&mask);
    g_assert_cmpint(sigismember(&mask, SIGSEGV), ==, 0);
    g_assert_cmpint(sigismember(&mask, SIGFPE), ==, 0);
    g_assert_cmpint(sigismember(&mask, SIGILL), ==, 0);
}

/* Handling of every other signal is left to the iothread. */
static void test_other_signals_blocked(void)
{
    sigset_t mask;

    signal_mask_of_new_thread(&mask);
    g_assert_cmpint(sigismember(&mask, SIGBUS), ==, 1);
    g_assert_cmpint(sigismember(&mask, SIGINT), ==, 1);
    g_assert_cmpint(sigismember(&mask, SIGTERM), ==, 1);
    g_assert_cmpint(sigismember(&mask, SIGALRM), ==, 1);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/thread/signals/fault-signals-not-blocked",
                    test_fault_signals_not_blocked);
    g_test_add_func("/thread/signals/other-signals-blocked",
                    test_other_signals_blocked);
    return g_test_run();
}
