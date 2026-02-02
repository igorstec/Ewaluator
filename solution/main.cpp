// solution/main.cpp

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <mqueue.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <iostream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef ORDERED_OUTPUT
#define ORDERED_OUTPUT 0
#endif

#ifndef STATE_SIZE
#define STATE_SIZE 4
#endif
#ifndef ACTION_SIZE
#define ACTION_SIZE 4
#endif
#ifndef NAME_SIZE
#define NAME_SIZE 4
#endif

static volatile sig_atomic_t g_got_sigint = 0;

static void sigint_handler(int) {
    if (!g_got_sigint) g_got_sigint = 1;
}

// ---------- helpers ----------

static void die_perror(const char *msg) {
    perror(msg);
    std::exit(1);
}

static void die_msg(const char *msg) {
    std::cerr << msg << "\n";
    std::exit(1);
}

[[noreturn]] static void die_interrupted() {
    std::exit(2);
}

static int set_cloexec_fd(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags == -1) return -1;
    if (fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == -1) return -1;
    return 0;
}

static void close_noerr(int &fd) {
    if (fd >= 0) {
        (void) close(fd);
        fd = -1;
    }
}

static void write_exact(int fd, const void *buf, size_t n) {
    const char *p = static_cast<const char *>(buf);
    size_t off = 0;
    while (off < n) {
        if (g_got_sigint) die_interrupted();
        ssize_t w = ::write(fd, p + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            die_perror("write");
        }
        if (w == 0) die_msg("write: unexpected 0");
        off += static_cast<size_t>(w);
    }
}

static void read_exact(int fd, void *buf, size_t n) {
    char *p = static_cast<char *>(buf);
    size_t off = 0;
    while (off < n) {
        if (g_got_sigint) die_interrupted();
        ssize_t r = ::read(fd, p + off, n - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            die_perror("read");
        }
        if (r == 0) die_msg("read: unexpected EOF");
        off += static_cast<size_t>(r);
    }
}

static void read_exact_allow_eof(int fd, void *buf, size_t n, bool &eof) {
    char *p = static_cast<char *>(buf);
    size_t off = 0;
    eof = false;
    while (off < n) {
        if (g_got_sigint) die_interrupted();
        ssize_t r = ::read(fd, p + off, n - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            die_perror("read");
        }
        if (r == 0) {
            eof = true;
            return;
        }
        off += static_cast<size_t>(r);
    }
}

static std::string read_line_fixed(int fd, size_t size) {
    std::string s(size, '\0');
    read_exact(fd, s.data(), size);
    char nl = 0;
    read_exact(fd, &nl, 1);
    if (nl != '\n') die_msg("Expected newline");
    return s;
}

static void write_line_fixed(int fd, const std::string &s, size_t size) {
    if (s.size() != size) die_msg("write_line_fixed: wrong size");
    write_exact(fd, s.data(), size);
    const char nl = '\n';
    write_exact(fd, &nl, 1);
}

static void waitpid_nointr(pid_t pid, int *status) {
    while (true) {
        pid_t r = ::waitpid(pid, status, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            die_perror("waitpid");
        }
        return;
    }
}

// ---------- child spawn ----------

struct ChildProcess {
    pid_t pid{-1};
    int fd_in{-1}; // parent writes -> child stdin
    int fd_out{-1}; // parent reads  <- child stdout
};

static ChildProcess spawn_child_execv(const char *path,
                                      const std::vector<std::string> &args,
                                      const sigset_t &orig_sigmask) {
    int to_child[2] = {-1, -1};
    int from_child[2] = {-1, -1};

    if (pipe(to_child) == -1) die_perror("pipe");
    if (pipe(from_child) == -1) die_perror("pipe");

    if (set_cloexec_fd(to_child[0]) || set_cloexec_fd(to_child[1]) ||
        set_cloexec_fd(from_child[0]) || set_cloexec_fd(from_child[1])) {
        die_perror("fcntl(FD_CLOEXEC)");
    }

    pid_t pid = fork();
    if (pid < 0) die_perror("fork");

    if (pid == 0) {
        // Restore original signal mask before exec.
        if (sigprocmask(SIG_SETMASK, &orig_sigmask, nullptr) == -1) {
            perror("sigprocmask");
            std::exit(1);
        }

        if (dup2(to_child[0], STDIN_FILENO) == -1) {
            perror("dup2");
            std::exit(1);
        }
        if (dup2(from_child[1], STDOUT_FILENO) == -1) {
            perror("dup2");
            std::exit(1);
        }

        close(to_child[0]);
        close(to_child[1]);
        close(from_child[0]);
        close(from_child[1]);

        std::vector<char *> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char *>(path));
        for (auto const &s: args) argv.push_back(const_cast<char *>(s.c_str()));
        argv.push_back(nullptr);

        execv(path, argv.data());
        perror("execv");
        std::exit(1);
    }

    close(to_child[0]);
    close(from_child[1]);

    ChildProcess cp;
    cp.pid = pid;
    cp.fd_in = to_child[1];
    cp.fd_out = from_child[0];
    return cp;
}

// ---------- SHM ----------

struct SharedState {
    sem_t lock; // binary semaphore for counters/flags
    sem_t sem_gpu; // maxConcurrentPolicyCalls
    sem_t sem_cpu; // maxConcurrentCalls
    sem_t sem_envs; // maxActiveEnvironments

    uint64_t submitted;
    uint64_t completed;
    int input_done; // 0/1
    int shutting_down; // 0/1
};

static void shm_lock(SharedState *s) {
    while (sem_wait(&s->lock) == -1) {
        if (errno == EINTR) {
            if (g_got_sigint) die_interrupted();
            continue;
        }
        die_perror("sem_wait(lock)");
    }
}

static void shm_unlock(SharedState *s) {
    if (sem_post(&s->lock) == -1) die_perror("sem_post(lock)");
}

// ---------- mqueue messages ----------

enum class ResultKind : uint32_t { RESULT = 1, INPUT_EOF = 2 };

struct JobMsg {
    uint64_t seq;
    char name[NAME_SIZE];
};

struct PolicyReqMsg {
    pid_t reply_owner; // episode worker pid
    uint32_t _pad;
    char state[STATE_SIZE];
};

struct PolicyRespMsg {
    char action[ACTION_SIZE];
};

struct ResultMsg {
    ResultKind kind;
    uint32_t _pad;
    uint64_t seq;
    char name[NAME_SIZE];
    char terminal[STATE_SIZE];
};

static std::string mq_name_jobs(pid_t root) { return "/eval_jobs_" + std::to_string(root); }
static std::string mq_name_policy(pid_t root) { return "/eval_policy_" + std::to_string(root); }
static std::string mq_name_results(pid_t root) { return "/eval_results_" + std::to_string(root); }

static std::string mq_name_reply(pid_t root, pid_t owner) {
    return "/eval_reply_" + std::to_string(root) + "_" + std::to_string(owner);
}

static mqd_t mq_open_or_die(const std::string &name, int oflag, mode_t mode,
                            struct mq_attr *attr_or_null) {
    mqd_t q = mq_open(name.c_str(), oflag, mode, attr_or_null);
    if (q == (mqd_t) - 1) die_perror(("mq_open " + name).c_str());
    (void) set_cloexec_fd(static_cast<int>(q));
    return q;
}

static void mq_send_or_die(mqd_t q, const void *msg, size_t len, unsigned prio = 0) {
    while (mq_send(q, static_cast<const char *>(msg), len, prio) == -1) {
        if (errno == EINTR) {
            if (g_got_sigint) die_interrupted();
            continue;
        }
        die_perror("mq_send");
    }
}

static ssize_t mq_recv_or_die(mqd_t q, void *buf, size_t bufsz, unsigned *prio = nullptr) {
    while (true) {
        ssize_t r = mq_receive(q, static_cast<char *>(buf), bufsz, prio);
        if (r >= 0) return r;
        if (errno == EINTR) {
            if (g_got_sigint) return -1;
            continue;
        }
        die_perror("mq_receive");
    }
}

// ---------- workers ----------

static void input_reader_proc(SharedState *shm, mqd_t jobs_q, mqd_t results_q) {
    uint64_t seq = 0;
    while (!g_got_sigint) {
        JobMsg job{};
        job.seq = seq;

        bool eof = false;
        read_exact_allow_eof(STDIN_FILENO, job.name, NAME_SIZE, eof);
        if (eof) break;

        char nl = 0;
        bool eof2 = false;
        read_exact_allow_eof(STDIN_FILENO, &nl, 1, eof2);
        if (eof2) break;
        if (nl != '\n') die_msg("Input format error (newline)");

        mq_send_or_die(jobs_q, &job, sizeof(JobMsg), 0);

        shm_lock(shm);
        shm->submitted++;
        shm_unlock(shm);

        seq++;
    }

    shm_lock(shm);
    shm->input_done = 1;
    shm_unlock(shm);

    ResultMsg eofmsg{};
    eofmsg.kind = ResultKind::INPUT_EOF;
    mq_send_or_die(results_q, &eofmsg, sizeof(ResultMsg), 0);

    std::exit(g_got_sigint ? 2 : 0);
}

static void policy_worker_proc(SharedState *shm,
                               const char *policyPath,
                               const std::vector<std::string> &extraArgs,
                               int policyIndex,
                               const sigset_t &orig_sigmask,
                               pid_t root_pid) {
    mqd_t policy_q = mq_open_or_die(mq_name_policy(root_pid), O_RDONLY | O_CLOEXEC, 0600, nullptr);

    std::vector<std::string> pargs;
    pargs.push_back(std::to_string(policyIndex));
    pargs.insert(pargs.end(), extraArgs.begin(), extraArgs.end());
    ChildProcess policy = spawn_child_execv(policyPath, pargs, orig_sigmask);

    std::unordered_map<pid_t, mqd_t> reply_cache;

    PolicyReqMsg req{};
    while (!g_got_sigint) {
        if (shm->shutting_down) break;

        ssize_t r = mq_recv_or_die(policy_q, &req, sizeof(req));
        if (r < 0) break;
        if (static_cast<size_t>(r) != sizeof(req)) die_msg("policy_q: bad message size");

        // Policy "working": GPU + CPU from state->action.
        while (sem_wait(&shm->sem_gpu) == -1) {
            if (errno == EINTR) {
                if (g_got_sigint) goto shutdown;
                continue;
            }
            die_perror("sem_wait(sem_gpu)");
        }
        while (sem_wait(&shm->sem_cpu) == -1) {
            if (errno == EINTR) {
                if (g_got_sigint) {
                    sem_post(&shm->sem_gpu);
                    goto shutdown;
                }
                continue;
            }
            die_perror("sem_wait(sem_cpu)");
        }

        std::string state(req.state, req.state + STATE_SIZE);
        write_line_fixed(policy.fd_in, state, STATE_SIZE);
        std::string action = read_line_fixed(policy.fd_out, ACTION_SIZE);

        if (sem_post(&shm->sem_cpu) == -1) die_perror("sem_post(sem_cpu)");
        if (sem_post(&shm->sem_gpu) == -1) die_perror("sem_post(sem_gpu)");

        pid_t owner = req.reply_owner;
        auto it = reply_cache.find(owner);
        if (it == reply_cache.end()) {
            std::string reply_name = mq_name_reply(root_pid, owner);
            mqd_t rq = mq_open(reply_name.c_str(), O_WRONLY | O_CLOEXEC);
            if (rq == (mqd_t) - 1) die_perror(("mq_open reply " + reply_name).c_str());
            (void) set_cloexec_fd(static_cast<int>(rq));
            it = reply_cache.emplace(owner, rq).first;
        }

        PolicyRespMsg resp{};
        std::memcpy(resp.action, action.data(), ACTION_SIZE);
        mq_send_or_die(it->second, &resp, sizeof(resp), 0);
    }

shutdown:
    if (policy.pid > 0) {
        (void) kill(policy.pid, SIGINT);
        int st = 0;
        waitpid_nointr(policy.pid, &st);
    }
    close_noerr(policy.fd_in);
    close_noerr(policy.fd_out);

    for (auto &kv: reply_cache) mq_close(kv.second);
    mq_close(policy_q);

    std::exit(g_got_sigint ? 2 : 0);
}

static void episode_worker_proc(SharedState *shm,
                                const char *envPath,
                                const std::vector<std::string> &extraArgs,
                                const sigset_t &orig_sigmask,
                                pid_t root_pid) {
    mqd_t jobs_q = mq_open_or_die(mq_name_jobs(root_pid), O_RDONLY | O_CLOEXEC, 0600, nullptr);
    mqd_t policy_q = mq_open_or_die(mq_name_policy(root_pid), O_WRONLY | O_CLOEXEC, 0600, nullptr);
    mqd_t results_q = mq_open_or_die(mq_name_results(root_pid), O_WRONLY | O_CLOEXEC, 0600, nullptr);

    std::string reply_name = mq_name_reply(root_pid, getpid());
    mq_unlink(reply_name.c_str());
    mq_attr rattr{};
    rattr.mq_maxmsg = 10;
    rattr.mq_msgsize = sizeof(PolicyRespMsg);
    mqd_t reply_q = mq_open_or_die(reply_name, O_CREAT | O_RDONLY | O_CLOEXEC, 0600, &rattr);

    JobMsg job{};
    PolicyRespMsg presp{};

    while (!g_got_sigint) {
        if (shm->shutting_down) break;

        ssize_t r = mq_recv_or_die(jobs_q, &job, sizeof(job));
        if (r < 0) break;
        if (static_cast<size_t>(r) != sizeof(job)) die_msg("jobs_q: bad message size");

        // Active environment slot for whole episode.
        while (sem_wait(&shm->sem_envs) == -1) {
            if (errno == EINTR) {
                if (g_got_sigint) goto shutdown;
                continue;
            }
            die_perror("sem_wait(sem_envs)");
        }

        // Env startup "working" until initial state printed.
        while (sem_wait(&shm->sem_cpu) == -1) {
            if (errno == EINTR) {
                if (g_got_sigint) {
                    sem_post(&shm->sem_envs);
                    goto shutdown;
                }
                continue;
            }
            die_perror("sem_wait(sem_cpu)");
        }

        std::string testName(job.name, job.name + NAME_SIZE);
        std::vector<std::string> eargs;
        eargs.push_back(testName);
        eargs.insert(eargs.end(), extraArgs.begin(), extraArgs.end());

        ChildProcess env = spawn_child_execv(envPath, eargs, orig_sigmask);

        std::string state = read_line_fixed(env.fd_out, STATE_SIZE);

        if (sem_post(&shm->sem_cpu) == -1) die_perror("sem_post(sem_cpu)");

        // Main episode loop.
        while (!g_got_sigint && !shm->shutting_down && !state.empty() && state[0] != 'T') {
            // Ask policy for action.
            PolicyReqMsg req{};
            req.reply_owner = getpid();
            std::memcpy(req.state, state.data(), STATE_SIZE);
            mq_send_or_die(policy_q, &req, sizeof(req), 0);

            ssize_t rr = mq_recv_or_die(reply_q, &presp, sizeof(presp));
            if (rr < 0) break;
            if (static_cast<size_t>(rr) != sizeof(presp)) die_msg("reply_q: bad message size");
            std::string action(presp.action, presp.action + ACTION_SIZE);

            // Env step "working" from reading action until printing new state.
            while (sem_wait(&shm->sem_cpu) == -1) {
                if (errno == EINTR) {
                    if (g_got_sigint) break;
                    continue;
                }
                die_perror("sem_wait(sem_cpu)");
            }
            if (g_got_sigint || shm->shutting_down) {
                (void) sem_post(&shm->sem_cpu);
                break;
            }

            write_line_fixed(env.fd_in, action, ACTION_SIZE);
            state = read_line_fixed(env.fd_out, STATE_SIZE);

            if (sem_post(&shm->sem_cpu) == -1) die_perror("sem_post(sem_cpu)");
        }

        // Finish env (wait).
        if (g_got_sigint || shm->shutting_down) {
            (void) kill(env.pid, SIGINT);
        }
        close_noerr(env.fd_in);
        close_noerr(env.fd_out);
        int est = 0;
        waitpid_nointr(env.pid, &est);

        if (sem_post(&shm->sem_envs) == -1) die_perror("sem_post(sem_envs)");

        if (g_got_sigint) break;
        if (shm->shutting_down) break;

        // Send result to controller.
        ResultMsg res{};
        res.kind = ResultKind::RESULT;
        res.seq = job.seq;
        std::memcpy(res.name, job.name, NAME_SIZE);
        if (state.size() != STATE_SIZE) die_msg("terminal state wrong size");
        std::memcpy(res.terminal, state.data(), STATE_SIZE);
        mq_send_or_die(results_q, &res, sizeof(res), 0);
    }

shutdown:
    mq_close(reply_q);
    mq_unlink(reply_name.c_str());

    mq_close(results_q);
    mq_close(policy_q);
    mq_close(jobs_q);

    std::exit(g_got_sigint ? 2 : 0);
}

// ---------- controller output ----------

struct StoredRes {
    std::string name;
    std::string terminal;
};

static void print_line(const StoredRes &r) {
    std::cout.write(r.name.data(), NAME_SIZE);
    std::cout << ' ';
    std::cout.write(r.terminal.data(), STATE_SIZE);
    std::cout << '\n';
    std::cout.flush();
}

// ---------- main ----------

int main(int argc, char **argv) {
    // Install SIGINT handler
    struct sigaction sa{};
    sa.sa_handler = sigint_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, nullptr) == -1) die_perror("sigaction");

    if (argc < 6) {
        std::cerr << "Usage: evaluator policyPath envPath maxConcurrentPolicyCalls "
                "maxConcurrentCalls maxActiveEnvironments [extraArgs...]\n";
        return 1;
    }

    const char *policyPath = argv[1];
    const char *envPath = argv[2];

    long long maxPol = std::strtoll(argv[3], nullptr, 10);
    long long maxCalls = std::strtoll(argv[4], nullptr, 10);
    long long maxEnvs = std::strtoll(argv[5], nullptr, 10);
    if (maxPol <= 0 || maxCalls <= 0 || maxEnvs <= 0) return 1;

    std::vector<std::string> extraArgs;
    for (int i = 6; i < argc; ++i) extraArgs.emplace_back(argv[i]);

    // Save original signal mask.
    sigset_t orig_sigmask;
    if (sigprocmask(SIG_SETMASK, nullptr, &orig_sigmask) == -1) die_perror("sigprocmask(get)");

    pid_t root_pid = getpid();

    // Create SHM
    std::string shm_name = "/eval_shm_" + std::to_string(root_pid);
    int shm_fd = shm_open(shm_name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (shm_fd == -1) die_perror("shm_open");
    if (ftruncate(shm_fd, sizeof(SharedState)) == -1) die_perror("ftruncate");
    void *mem = mmap(nullptr, sizeof(SharedState), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (mem == MAP_FAILED) die_perror("mmap");
    (void) close(shm_fd);

    auto *shm = static_cast<SharedState *>(mem);
    std::memset(shm, 0, sizeof(*shm));

    if (sem_init(&shm->lock, 1, 1) == -1) die_perror("sem_init(lock)");
    if (sem_init(&shm->sem_gpu, 1, static_cast<unsigned>(maxPol)) == -1) die_perror("sem_init(sem_gpu)");
    if (sem_init(&shm->sem_cpu, 1, static_cast<unsigned>(maxCalls)) == -1) die_perror("sem_init(sem_cpu)");
    if (sem_init(&shm->sem_envs, 1, static_cast<unsigned>(maxEnvs)) == -1) die_perror("sem_init(sem_envs)");

    // Create message queues
    std::string q_jobs = mq_name_jobs(root_pid);
    std::string q_policy = mq_name_policy(root_pid);
    std::string q_results = mq_name_results(root_pid);
    mq_unlink(q_jobs.c_str());
    mq_unlink(q_policy.c_str());
    mq_unlink(q_results.c_str());

    mq_attr a_jobs{};
    a_jobs.mq_maxmsg = 10;
    a_jobs.mq_msgsize = sizeof(JobMsg);

    mq_attr a_policy{};
    a_policy.mq_maxmsg = 10;
    a_policy.mq_msgsize = sizeof(PolicyReqMsg);

    mq_attr a_results{};
    a_results.mq_maxmsg = 10;
    a_results.mq_msgsize = sizeof(ResultMsg);

    mqd_t jobs_q = mq_open_or_die(q_jobs, O_CREAT | O_RDWR | O_CLOEXEC, 0600, &a_jobs);
    mqd_t policy_q = mq_open_or_die(q_policy, O_CREAT | O_RDWR | O_CLOEXEC, 0600, &a_policy);
    mqd_t results_q = mq_open_or_die(q_results, O_CREAT | O_RDWR | O_CLOEXEC, 0600, &a_results);

    std::vector<pid_t> children;

    // Start input reader process
    pid_t inpid = fork();
    if (inpid < 0) die_perror("fork");
    if (inpid == 0) {
        input_reader_proc(shm, jobs_q, results_q);
    }
    children.push_back(inpid);

    // Start a small initial pool; scale with observed backlog to avoid spawning 1e6 immediately.
    long long maxEpisodeWorkers = std::min(maxEnvs, maxCalls);
    long long maxPolicyWorkers = std::min(maxPol, maxCalls);

    long long ep_workers = 0;
    long long pol_workers = 0;

    if (maxEpisodeWorkers <= 0 || maxPolicyWorkers <= 0) return 1;

    // Start at least one each.
    {
        pid_t pid = fork();
        if (pid < 0) die_perror("fork");
        if (pid == 0) episode_worker_proc(shm, envPath, extraArgs, orig_sigmask, root_pid);
        children.push_back(pid);
        ep_workers = 1;
    } {
        pid_t pid = fork();
        if (pid < 0) die_perror("fork");
        if (pid == 0) policy_worker_proc(shm, policyPath, extraArgs, 0, orig_sigmask, root_pid);
        children.push_back(pid);
        pol_workers = 1;
    }
    int next_policy_index = 1;

    // Controller: receive results and print.
    uint64_t next_to_print = 0;
    std::unordered_map<uint64_t, StoredRes> pending;

    bool saw_input_eof_msg = false;

    while (true) {
        if (g_got_sigint) break;

        // Scale up pools greedily based on backlog.
        uint64_t submitted = 0, completed = 0;
        int input_done = 0;
        shm_lock(shm);
        submitted = shm->submitted;
        completed = shm->completed;
        input_done = shm->input_done;
        shm_unlock(shm);

        uint64_t backlog = (submitted >= completed) ? (submitted - completed) : 0;

        while (!g_got_sigint && backlog > static_cast<uint64_t>(ep_workers) && ep_workers < maxEpisodeWorkers) {
            pid_t pid = fork();
            if (pid < 0) die_perror("fork");
            if (pid == 0) episode_worker_proc(shm, envPath, extraArgs, orig_sigmask, root_pid);
            children.push_back(pid);
            ep_workers++;
        }

        // Policy workers never need to exceed episode workers.
        long long pol_target = std::min(maxPolicyWorkers, ep_workers);
        while (!g_got_sigint && pol_workers < pol_target) {
            pid_t pid = fork();
            if (pid < 0) die_perror("fork");
            if (pid == 0) policy_worker_proc(shm, policyPath, extraArgs, next_policy_index, orig_sigmask, root_pid);
            children.push_back(pid);
            pol_workers++;
            next_policy_index++;
        }

        // Termination check.
        if (input_done && completed == submitted && (ORDERED_OUTPUT ? pending.empty() : true)) {
            break;
        }

        ResultMsg msg{};
        ssize_t r = mq_recv_or_die(results_q, &msg, sizeof(msg));
        if (r < 0) break;
        if (static_cast<size_t>(r) != sizeof(msg)) die_msg("results_q: bad message size");

        if (msg.kind == ResultKind::INPUT_EOF) {
            saw_input_eof_msg = true;
            continue;
        }

        if (msg.kind != ResultKind::RESULT) continue;

        StoredRes sr;
        sr.name.assign(msg.name, msg.name + NAME_SIZE);
        sr.terminal.assign(msg.terminal, msg.terminal + STATE_SIZE);

        if (ORDERED_OUTPUT) {
            pending.emplace(msg.seq, sr);
            while (true) {
                auto it = pending.find(next_to_print);
                if (it == pending.end()) break;
                print_line(it->second);
                pending.erase(it);
                next_to_print++;
            }
        } else {
            print_line(sr);
        }

        shm_lock(shm);
        shm->completed++;
        shm_unlock(shm);
    }

    // Shutdown: tell children to stop and wait.
    shm_lock(shm);
    shm->shutting_down = 1;
    shm_unlock(shm);

    for (pid_t p: children) {
        if (p > 0) (void) kill(p, SIGINT);
    }

    for (pid_t p: children) {
        if (p <= 0) continue;
        int st = 0;
        waitpid_nointr(p, &st);
    }

    uint64_t final_submitted = 0, final_completed = 0;
    int final_input_done = 0;
    shm_lock(shm);
    final_submitted = shm->submitted;
    final_completed = shm->completed;
    final_input_done = shm->input_done;
    shm_unlock(shm);

    int exit_code = 1;
    if (g_got_sigint) {
        exit_code = 2;
    } else if (final_input_done && final_completed == final_submitted) {
        exit_code = 0;
    } else if (saw_input_eof_msg) {
        exit_code = 0;
    } else {
        exit_code = 1;
    }

    mq_close(jobs_q);
    mq_close(policy_q);
    mq_close(results_q);
    mq_unlink(q_jobs.c_str());
    mq_unlink(q_policy.c_str());
    mq_unlink(q_results.c_str());

    sem_destroy(&shm->lock);
    sem_destroy(&shm->sem_gpu);
    sem_destroy(&shm->sem_cpu);
    sem_destroy(&shm->sem_envs);

    munmap(shm, sizeof(SharedState));
    shm_unlink(shm_name.c_str());

    return exit_code;
}
