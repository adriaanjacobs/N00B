// Minimal test harness, without dependencies.
//
//  TEST(name) { ... }      registers a test
//  CHECK(cond), CHECK_EQ(a, b)
//  expect_death(fn, msg, sig)  `fn` must die of `sig`, printing `msg`
//
// `run_tests` runs every test (or those whose name contains argv[1]) in a forked child with a
//  timeout, so a crash or deadlock in one test is reported under its name and the others still run.
#pragma once

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <functional>
#include <string>
#include <vector>

#define CHECK(cond) do {                                                                \
        if (!(cond)) {                                                                  \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond);    \
            abort();                                                                    \
        }                                                                               \
    } while (0)

#define CHECK_EQ(a, b) do {                                                             \
        auto _a = (a);                                                                  \
        auto _b = (b);                                                                  \
        if (!(_a == _b)) {                                                              \
            fprintf(stderr, "%s:%d: CHECK_EQ(%s, %s) failed: 0x%llx != 0x%llx\n",       \
                __FILE__, __LINE__, #a, #b, (unsigned long long) _a, (unsigned long long) _b); \
            abort();                                                                    \
        }                                                                               \
    } while (0)

struct Test {
    const char* name;
    void (*fn)();
};

inline std::vector<Test>& all_tests() {
    static std::vector<Test> tests;
    return tests;
}

struct TestRegistrar {
    TestRegistrar(const char* name, void (*fn)()) { all_tests().push_back({name, fn}); }
};

#define TEST(name)                                                  \
    static void test_##name();                                      \
    static TestRegistrar registrar_##name{#name, test_##name};      \
    static void test_##name()

// per test, in seconds
#ifndef TEST_TIMEOUT
#define TEST_TIMEOUT 120
#endif

inline int run_tests(int argc, char** argv) {
    int ran = 0, failed = 0;
    for (auto& test : all_tests()) {
        if (argc > 1 && !strstr(test.name, argv[1]))
            continue;
        ran++;
        fprintf(stderr, "[ RUN  ] %s\n", test.name);
        fflush(stdout);
        fflush(stderr);
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            abort();
        }
        if (pid == 0) {
            alarm(TEST_TIMEOUT);
            test.fn();
            fflush(stdout);
            _exit(0);
        }
        int status;
        if (waitpid(pid, &status, 0) != pid) {
            perror("waitpid");
            abort();
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            fprintf(stderr, "[  OK  ] %s\n", test.name);
        } else {
            failed++;
            if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM)
                fprintf(stderr, "[ FAIL ] %s: timed out after %ds\n", test.name, TEST_TIMEOUT);
            else if (WIFSIGNALED(status))
                fprintf(stderr, "[ FAIL ] %s: killed by signal %d (%s)\n", test.name, WTERMSIG(status), strsignal(WTERMSIG(status)));
            else
                fprintf(stderr, "[ FAIL ] %s: exit status %d\n", test.name, WEXITSTATUS(status));
        }
    }
    fprintf(stderr, "%d/%d tests passed\n", ran - failed, ran);
    return (ran == 0 || failed) ? 1 : 0;
}

// Run `fn` in a child process, which must die of `sig` and print `expected` to stderr.
inline void expect_death(const std::function<void()>& fn, const char* expected, int sig = SIGABRT) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]);
        signal(sig, SIG_DFL);
        fn();
        _exit(0);
    }
    close(fds[1]);
    std::string output;
    char buf[512];
    ssize_t len;
    while ((len = read(fds[0], buf, sizeof(buf))) > 0)
        output.append(buf, len);
    close(fds[0]);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != sig || output.find(expected) == std::string::npos) {
        fprintf(stderr, "expected death by signal %d with \"%s\", got status 0x%x and output:\n%s\n",
            sig, expected, status, output.c_str());
        abort();
    }
}

// log-uniform sizes in [1, 2^max_log2], which is how allocation sizes tend to be distributed
template<typename Rng>
size_t random_size(Rng& rng, unsigned max_log2) {
    unsigned bits = rng() % max_log2 + 1;
    return 1 + rng() % (1ULL << bits);
}
