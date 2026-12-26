
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace lab {
constexpr uint16_t EtherType = 0x88b5;
constexpr size_t Ethernet = 14, Header = 40, Payload = Ethernet + Header;
constexpr size_t MaxFrame = 1514;
constexpr uint64_t Limit = 200000, TimeoutFlag = 1ull << 63;
constexpr uint64_t BadDataFlag = 1ull << 62, TimeMask = BadDataFlag - 1;
enum Type : uint32_t { Ready = 1, Data = 2, Stop = 3, StopAck = 4 };

inline void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
inline void put(uint8_t *p, uint32_t x) {
    p[0] = uint8_t(x >> 24);
    p[1] = uint8_t(x >> 16);
    p[2] = uint8_t(x >> 8);
    p[3] = uint8_t(x);
}
inline uint32_t get(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}
struct Config {
    uint32_t id = 1, nodes = 3, bytes = 1024, run = 1, seconds = 600;
    uint64_t timeout_ns = 1000000000ull, startup_ns = 120000000000ull;
};
struct Frame {
    std::array<uint8_t, MaxFrame> storage{};
    uint8_t *data = storage.data();
    Frame() = default;
    Frame(const Frame &f) { *this = f; }
    Frame &operator=(const Frame &f) {
        if (this != &f) {
            require(f.length <= MaxFrame, "Frame too large");
            data = storage.data();
            length = f.length;
            std::memcpy(data, f.data, length);
        }
        return *this;
    }
    uint32_t length = 0;
    uint32_t field(size_t i) const { return get(data + Ethernet + 4 * i); }
    void field(size_t i, uint32_t v) { put(data + Ethernet + 4 * i, v); }
};
inline void prepare(Frame &p, const Config &c, Type type, uint32_t cycle, uint32_t flags = 0) {
    std::fill_n(p.data, 6, 0xff);
    if (type != Data)
        std::fill(p.data + Payload, p.data + 60, 0);
    p.data[12] = uint8_t(EtherType >> 8);
    p.data[13] = uint8_t(EtherType);
    p.field(0, 0x4c414258);
    p.field(1, 2);
    p.field(2, c.run);
    p.field(3, type);
    p.field(4, c.id);
    p.field(5, c.nodes);
    p.field(6, c.bytes);
    p.field(7, c.seconds);
    p.field(8, cycle);
    p.field(9, flags);
    p.length = uint32_t(std::max<size_t>(60, Payload + (type == Data ? c.bytes : 0)));
}
inline bool decode(const Frame &p, const Config &c) {
    if (p.length < Payload || p.length > MaxFrame || p.data[12] != uint8_t(EtherType >> 8) ||
        p.data[13] != uint8_t(EtherType) || p.field(0) != 0x4c414258 || p.field(2) != c.run)
        return false;
    require(p.field(1) == 2 && p.field(5) == c.nodes && p.field(6) == c.bytes &&
                p.field(7) == c.seconds,
            "Different version/nodes/bytes/duration on participants");
    require(p.field(3) >= Ready && p.field(3) <= StopAck && p.field(4) >= 1 &&
                p.field(4) <= c.nodes,
            "Invalid header");
    auto expected = std::max<size_t>(60, Payload + (p.field(3) == Data ? c.bytes : 0));
    require(p.length == expected, "Invalid frame size");
    return true;
}
inline uint8_t original(uint32_t cycle, uint32_t offset) {
    return uint8_t(cycle * 17u + offset * 13u);
}
inline bool verify(const Frame &p, const Config &c, uint32_t increments) {
    const auto cycle = p.field(8);
    uint32_t mismatch = 0;
    for (uint32_t i = 0; i < c.bytes; ++i)
        mismatch |= p.data[Payload + i] ^ uint8_t(original(cycle, i) + increments);
    return mismatch == 0;
}
inline void increment(Frame &p, const Config &c) {
    for (uint32_t i = 0; i < c.bytes; ++i)
        ++p.data[Payload + i];
}
// Проверка и изменение каждого принятого байта за один проход.
inline bool transform(Frame &p, const Config &c, uint32_t cycle) {
    uint32_t mismatch = 0;
    for (uint32_t i = 0; i < c.bytes; ++i) {
        uint8_t v = p.data[Payload + i];
        mismatch |= v ^ uint8_t(original(cycle, i) + c.id - 1);
        p.data[Payload + i] = uint8_t(v + 1);
    }
    return mismatch == 0;
}
struct Event {
    uint64_t cycle, offset, duration, tx, gap;
};
struct Trace {
    std::vector<Event> events;
    uint64_t used = 0, omitted = 0, maxLocal = 0, maxGap = 0;
    bool enabled = false;
    explicit Trace(bool diag = false) : events(65536), enabled(diag) {}
    void record(uint64_t cycle, uint64_t offset, uint64_t duration, uint64_t tx, uint64_t gap) {
        if (used < events.size())
            events[used++] = {cycle, offset, duration, tx, gap};
        else
            ++omitted;
    }
};
struct Results {
    // Вся память создаётся и заполняется ДО обмена. Старшие биты — статус.
    std::vector<uint64_t> samples;
    Trace trace;
    uint64_t maxBetween = 0;
    size_t used = 0;
    uint64_t active_ns = 0;
    bool complete = false;
    explicit Results(size_t capacity) : samples(capacity, 0) {}
};

// Transport: now(), send(Frame), receive(Frame), idle(), interrupted().
// Внутри измеряемого пути нет выделения памяти, сна или файлового вывода.
template <class Transport>
void coordinator(Transport &net, const Config &c, Results &r, uint64_t duration_ns) {
    Frame tx, rx;
    uint32_t ready = 1u << 1;
    const uint32_t everyone = ((1u << (c.nodes + 1)) - 1) & ~1u;
    const auto waiting = net.now();
    while (ready != everyone) {
        require(!net.interrupted(), "Interrupted before start");
        require(net.now() - waiting < c.startup_ns, "READY timeout: check RX queue and nodes");
        if (net.receive(rx) && decode(rx, c) && rx.field(3) == Ready)
            ready |= 1u << rx.field(4);
        net.idle();
    }
    const auto begin = net.now();
    uint32_t cycle = 0;
    uint64_t previous = begin;
    while (true) {
        require(!net.interrupted(), "Interrupted during run");

        net.begin_frame(tx);
        prepare(tx, c, Data, cycle);
        for (uint32_t i = 0; i < c.bytes; ++i)
            tx.data[Payload + i] = original(cycle, i);
        const auto start = net.now();
        if (start - begin >= duration_ns)
            break;
        require(r.used < r.samples.size(), "Sample capacity exhausted; increase --max-cycles");
        r.maxBetween = std::max(r.maxBetween, start - previous);
        const auto recorded = r.used;
        try {
            increment(tx, c);
            net.send(tx);
            const auto sent = r.trace.enabled ? net.now() : start;
            uint64_t last = sent, gap = 0;
            uint32_t spins = 0;
            bool returned = false;
            uint64_t finish = 0;
            while (!returned) {
                if (net.receive(rx) && decode(rx, c) && rx.field(3) == Data &&
                    rx.field(4) == c.nodes && rx.field(8) == cycle) {
                    finish = net.now();
                    returned = true;
                    break;
                }
                net.idle();
                if ((++spins & 31) != 0)
                    continue;
                const auto now = net.now();
                if (r.trace.enabled) {
                    gap = std::max(gap, now - last);
                    last = now;
                }
                if (now - start >= c.timeout_ns || net.interrupted()) {
                    r.samples[r.used++] = (now - start) | TimeoutFlag;
                    r.active_ns = now - begin;
                    require(false, "Cycle timeout/interruption; partial cycle saved");
                }
            }
            previous = finish;
            if (r.trace.enabled)
                gap = std::max(gap, finish - last);
            if (finish - start > Limit)
                r.trace.record(cycle, start - begin, finish - start, sent - start, gap);
            // Конечная проверка — после остановки таймера
            const bool valid = rx.field(9) == 0 && verify(rx, c, c.nodes);
            net.release();
            r.samples[r.used++] = (finish - start) | (valid ? 0 : BadDataFlag);
            r.active_ns = finish - begin;
            require(valid, "Payload verification failed; cycle saved as bad_data");
        } catch (...) {
            // Сбой транспорта/заголовка тоже не должен скрыть начатый цикл.
            if (r.used == recorded)
                r.samples[r.used++] = (net.now() - start) | TimeoutFlag;
            r.active_ns = net.now() - begin;
            throw;
        }
        ++cycle;
    }
    r.active_ns = net.now() - begin;
    require(!net.interrupted() && r.used > 0, "Incomplete measurement");
    r.complete = true;
}

template <class Transport>
void participant(Transport &net, const Config &c, uint64_t &forwarded, Trace *trace = nullptr) {
    Frame rx, control;
    const auto begin = net.now();
    auto last = begin, ready_at = begin;
    uint32_t expected = 0;
    bool active = false;
    const bool diag = trace && trace->enabled;
    uint32_t spins = 0;
    uint64_t sample = begin, gap = 0;
    while (true) {
        if ((spins++ & 31) == 0) {
            require(!net.interrupted(), "Interrupted participant");
            const auto now = net.now();
            if (diag && active)
                gap = std::max(gap, now - sample);
            sample = now;
            require(now - last < (active ? c.timeout_ns + 1000000000ull : c.startup_ns),
                    "Participant timeout: predecessor/coordinator stopped");
            if (!active && now >= ready_at) {
                prepare(control, c, Ready, 0);
                net.send(control);
                ready_at = now + 100000000;
            }
        }
        if (net.receive(rx) && decode(rx, c)) {
            if (rx.field(3) == Stop && rx.field(4) == 1) {
                const bool failed = rx.field(9) != 0 || rx.field(8) != forwarded;
                prepare(control, c, StopAck, rx.field(8), failed ? 1 : 0);
                net.send(control);
                const auto until = net.now() + 750000000;
                // Повторно ACK, если первый ACK или STOP потерялся.
                while (net.now() < until && !net.interrupted()) {
                    if (net.receive(rx) && decode(rx, c) && rx.field(3) == Stop && rx.field(4) == 1)
                        net.send(control);
                    net.idle();
                }
                require(!failed, "Coordinator stopped with an error");
                return;
            }
            if (rx.field(3) == Data && rx.field(4) == c.id - 1 && rx.field(8) == expected) {
                const auto input = diag ? net.now() : 0;
                if (diag && active)
                    gap = std::max(gap, input - sample);
                active = true;
                const bool valid = transform(rx, c, expected);
                rx.field(4, c.id);
                if (!valid)
                    rx.field(9, rx.field(9) | 1u);
                net.send(rx);
                ++expected;
                ++forwarded;
                last = net.now();
                if (diag) {
                    const auto local = last - input;
                    trace->maxLocal = std::max(trace->maxLocal, local);
                    trace->maxGap = std::max(trace->maxGap, gap);
                    if (local >= 10000 || gap >= 30000)
                        trace->record(expected - 1, input - begin, local, local, gap);
                    gap = 0;
                    sample = last;
                }
            }
        }
        net.idle();
    }
}
template <class Transport>
bool stop_all(Transport &net, const Config &c, uint32_t count, bool failed) {
    Frame tx, rx;
    prepare(tx, c, Stop, count, failed ? 1 : 0);
    const auto begin = net.now();
    auto send_at = begin;
    uint32_t ack = 1u << 1;
    const uint32_t everyone = ((1u << (c.nodes + 1)) - 1) & ~1u;
    while (net.now() - begin < 500000000) {
        if (net.now() >= send_at) {
            net.send(tx);
            send_at = net.now() + 50000000;
        }
        if (net.receive(rx) && decode(rx, c) && rx.field(3) == StopAck && rx.field(8) == count) {
            if (rx.field(9) && !failed)
                return false;
            ack |= 1u << rx.field(4);
        }
        if (ack == everyone)
            return true;
        net.idle();
    }
    return false;
}
} // namespace lab

#ifndef LAB_PROTOCOL_ONLY
#ifndef __linux__
#error "AF_XDP requires Linux"
#endif
#include <linux/if_link.h>
#include <linux/if_xdp.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>

using lab::require;
static volatile sig_atomic_t stopped = 0;
static void on_signal(int) { stopped = 1; }
static uint64_t now_ns() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC_RAW, &t);
    return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
}
static void relax_cpu() {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause");
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}
static void syscall_ok(int rc, const char *what) {
    if (rc < 0)
        throw std::runtime_error(std::string(what) + ": " + strerror(errno));
}
struct Options {
    lab::Config config;
    std::string iface, out = "node1.csv";
    uint32_t queue = 0;
    size_t max_cycles = 32000000;
    int cpu = -1, rt = 0;
    bool automatic = false, diagnose = false, copy = false, skb = false, lock = true;
};
static uint64_t number(const std::string &s) {
    require(!s.empty() && s.find_first_not_of("0123456789") == std::string::npos,
            "Expected nonnegative integer");
    size_t used = 0;
    auto n = std::stoull(s, &used);
    require(used == s.size(), "Invalid integer");
    return n;
}
static Options options(int argc, char **argv) {
    Options o;
    o.config.id = 0;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k == "--help") {
            std::cout << "Linux AF_XDP ring: node 1 -> 2 -> ... -> N -> 1\n"
                         "--id 1..N --nodes 2..10 --interface eth0\n"
                         "[--duration-sec 600 --bytes 1024 --run 1 --queue 0 --cpu N\n"
                         " --rt 0 --mode zero|copy|auto --xdp native|skb --out node1.csv\n"
                         " --timeout-ms 1000 --startup-sec 120\n"
                         " --max-cycles 32000000 --no-mlock --diagnose]\n";
            std::exit(0);
        }
        if (k == "--diagnose") {
            o.diagnose = true;
            continue;
        }
        if (k == "--no-mlock") {
            o.lock = false;
            continue;
        }
        require(i + 1 < argc, "Missing option value");
        std::string v = argv[++i];
        if (k == "--interface")
            o.iface = v;
        else if (k == "--out")
            o.out = v;
        else if (k == "--mode") {
            require(v == "auto" || v == "zero" || v == "copy", "Mode: auto|zero|copy");
            o.copy = v == "copy";
            o.automatic = v == "auto";
        } else if (k == "--xdp") {
            require(v == "native" || v == "skb", "XDP: native|skb");
            o.skb = v == "skb";
        } else {
            auto n = number(v);
            require(n <= UINT32_MAX, "Option is too large");
            if (k == "--id")
                o.config.id = uint32_t(n);
            else if (k == "--nodes")
                o.config.nodes = uint32_t(n);
            else if (k == "--bytes")
                o.config.bytes = uint32_t(n);
            else if (k == "--run")
                o.config.run = uint32_t(n);
            else if (k == "--duration-sec")
                o.config.seconds = uint32_t(n);
            else if (k == "--queue")
                o.queue = uint32_t(n);
            else if (k == "--max-cycles")
                o.max_cycles = size_t(n);
            else if (k == "--cpu") {
                require(n < CPU_SETSIZE, "CPU out of range");
                o.cpu = int(n);
            } else if (k == "--rt") {
                require(n <= 98, "RT priority: 0..98");
                o.rt = int(n);
            } else if (k == "--timeout-ms") {
                require(n >= 1 && n <= 60000, "Timeout: 1..60000 ms");
                o.config.timeout_ns = n * 1000000;
            } else if (k == "--startup-sec") {
                require(n >= 1 && n <= 3600, "Startup: 1..3600 sec");
                o.config.startup_ns = n * 1000000000;
            } else
                throw std::runtime_error("Unknown option: " + k);
        }
    }
    const auto &c = o.config;
    require(!o.iface.empty() && o.iface.size() < IFNAMSIZ, "Provide --interface NAME");
    require(c.nodes >= 2 && c.nodes <= 10 && c.id >= 1 && c.id <= c.nodes,
            "IDs: 1..nodes, nodes: 2..10");
    require(c.bytes >= 1 && c.bytes <= 1460 && c.run > 0 && c.seconds >= 1 && c.seconds <= 3600,
            "bytes: 1..1460, run>0, duration: 1..3600 sec");
    require(o.queue < 256 && o.max_cycles >= 1 && o.max_cycles <= 100000000,
            "queue: 0..255, max-cycles: 1..100000000");
    require(!o.skb || o.copy, "skb requires explicit --mode copy");
    return o;
}

#include "xdp.hpp"
using driver::Xdp;

static void affinity(const Options &o) {
    if (o.cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(o.cpu, &set);
        syscall_ok(sched_setaffinity(0, sizeof(set), &set), "CPU affinity");
    }
}
static void realtime(const Options &o) {
    if (o.lock)
        syscall_ok(mlockall(MCL_CURRENT | MCL_FUTURE), "mlockall (check locked-memory limit)");
    volatile unsigned char stack[65536];
    for (size_t i = 0; i < sizeof(stack); i += 4096)
        stack[i] = 0;
    if (o.rt) {
        sched_param p{};
        p.sched_priority = o.rt;
        syscall_ok(sched_setscheduler(0, SCHED_FIFO, &p), "SCHED_FIFO");
    }
}
static void normal() {
    sched_param p{};
    sched_setscheduler(0, SCHED_OTHER, &p);
    munlockall();
}
static void diagnostics(const Options &o, const lab::Trace &t, const Xdp &net, const rusage &before,
                        const rusage &after, uint64_t count, const std::string &error) {
    const auto prefix = o.out + ".node" + std::to_string(o.config.id);
    std::ofstream log(prefix + ".txt");
    log << "node=" << o.config.id << "\nrun=" << o.config.run << "\ncycles=" << count
        << "\nmode=" << (net.zero ? "zero-copy" : "copy") << "\nxdp=" << (o.skb ? "skb" : "native")
        << "\ncpu=" << o.cpu << "\nqueue=" << o.queue << "\ndiagnose=" << t.enabled
        << "\nTX_wakeups=" << net.kicks << "\nTX_retry=" << net.retry << "\nTX_waits=" << net.stalls
        << "\nRX_wakeups=" << net.polls << "\nminor_faults=" << after.ru_minflt - before.ru_minflt
        << "\nmajor_faults=" << after.ru_majflt - before.ru_majflt
        << "\ninvoluntary_switches=" << after.ru_nivcsw - before.ru_nivcsw
        << "\nmax_forward_ns=" << t.maxLocal << "\nmax_poll_gap_ns=" << t.maxGap
        << "\nevents=" << t.used << "\nevents_omitted=" << t.omitted << "\nerror=" << error << '\n';
    log << "fill_waits=" << net.fillWaits << '\n';
    net.statistics(log);
    log.close();
    std::ofstream events(prefix + ".events.csv");
    events << "cycle,offset_ns,duration_ns,send_phase_ns,max_poll_gap_ns\n";
    for (size_t i = 0; i < t.used; ++i) {
        const auto &e = t.events[i];
        events << e.cycle << ',' << e.offset << ',' << e.duration << ',' << e.tx << ',' << e.gap
               << '\n';
    }
    events.close();
    require(bool(events) && bool(log), "Could not write diagnostic files");
}
static int save(const Options &o, lab::Results &r, const std::string &error, const rusage &before,
                const rusage &after) {
    std::ofstream out(o.out);
    require(bool(out), "Cannot open CSV output");
    out << "cycle,global_us,status,elapsed_ns\n" << std::fixed << std::setprecision(3);
    size_t over = 0, failed = 0, completed = 0;
    uint64_t minimum = UINT64_MAX, maximum = 0;
    long double total = 0;
    for (size_t i = 0; i < r.used; ++i) {
        const auto value = r.samples[i], t = value & lab::TimeMask;
        const bool bad = value & (lab::TimeoutFlag | lab::BadDataFlag);
        const char *status = value & lab::TimeoutFlag
                                 ? "timeout_or_error"
                                 : (value & lab::BadDataFlag ? "bad_data" : "ok");
        out << i << ',' << t / 1000.0 << ',' << status << ',' << t << '\n';
        if (!bad && t > lab::Limit)
            ++over;
        if (bad)
            ++failed;
        else {
            ++completed;
            minimum = std::min(minimum, t);
            maximum = std::max(maximum, t);
            total += t;
        }
    }
    out.close();
    require(bool(out), "CSV write failed (disk full?)");
    const bool pass = r.complete && r.used > 0 && failed == 0 && over == 0 && error.empty();
    std::cout << "\nNode 1 | FULL RING 1 -> 2 -> ... -> N -> 1\n"
              << "Recorded=" << r.used << " | completed=" << completed << " | failed=" << failed
              << " | >200 us=" << over << "\nActive seconds=" << std::fixed << std::setprecision(6)
              << r.active_ns / 1e9 << " | requested=" << o.config.seconds << '\n';
    // CSV уже записан в хронологическом порядке; теперь допустима сортировка.
    auto end = std::remove_if(r.samples.begin(), r.samples.begin() + r.used,
                              [](uint64_t x) { return x & (lab::TimeoutFlag | lab::BadDataFlag); });
    std::sort(r.samples.begin(), end);
    if (completed) {
        const size_t rank = completed - completed / 100;
        std::cout << std::setprecision(3) << "us: min=" << minimum / 1000.0
                  << " | avg=" << double(total / completed / 1000)
                  << " | p99=" << r.samples[rank - 1] / 1000.0 << " | max=" << maximum / 1000.0
                  << '\n';
    }
    std::cout << "Page faults: minor=" << after.ru_minflt - before.ru_minflt
              << ", major=" << after.ru_majflt - before.ru_majflt
              << " | context switches: voluntary=" << after.ru_nvcsw - before.ru_nvcsw
              << ", involuntary=" << after.ru_nivcsw - before.ru_nivcsw
              << "\nResult: " << (pass ? "PASS" : "FAIL") << " | CSV=" << o.out << '\n';
    std::ofstream meta(o.out + ".meta.txt");
    meta << "interface=" << o.iface << "\nqueue=" << o.queue
         << "\nmode=" << (o.copy ? "copy" : "zero-copy") << "\nxdp=" << (o.skb ? "skb" : "native")
         << "\ncpu=" << o.cpu << "\nrt_priority=" << o.rt << "\nmlock=" << o.lock
         << "\nrun=" << o.config.run << "\nnodes=" << o.config.nodes << "\nbytes=" << o.config.bytes
         << "\nrequested_seconds=" << o.config.seconds << "\nactive_ns=" << r.active_ns
         << "\ndiagnose=" << o.diagnose << "\nevents_omitted=" << r.trace.omitted
         << "\nmax_between_cycles_ns=" << r.maxBetween << "\nrecorded=" << r.used
         << "\nfailed=" << failed << "\nover_200_us=" << over << "\ncomplete=" << r.complete
         << "\nresult=" << (pass ? "PASS" : "FAIL")
         << "\nminor_faults=" << after.ru_minflt - before.ru_minflt
         << "\nmajor_faults=" << after.ru_majflt - before.ru_majflt
         << "\ninvoluntary_switches=" << after.ru_nivcsw - before.ru_nivcsw << "\nerror=" << error
         << '\n';
    meta.close();
    require(bool(meta), "Metadata write failed");
    if (!error.empty())
        std::cerr << error << '\n';
    return !r.complete || failed || !error.empty() ? 1 : (pass ? 0 : 2);
}
int main(int argc, char **argv) {
    try {
        auto o = options(argc, argv);
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        // Первое обращение к памяти на выбранном CPU.
        affinity(o);
        rlimit limit{RLIM_INFINITY, RLIM_INFINITY};
        if (setrlimit(RLIMIT_MEMLOCK, &limit) < 0)
            std::cerr << "Cannot raise MEMLOCK; existing limit will be used\n";
        lab::Results results(o.config.id == 1 ? o.max_cycles : 0);
        results.trace.enabled = o.diagnose;
        std::unique_ptr<Xdp> connection;
        for (;;) {
            try {
                connection = std::make_unique<Xdp>(o);
                break;
            } catch (const std::runtime_error &e) {
                if (!o.automatic || o.skb || stopped)
                    throw;
                if (o.copy)
                    o.skb = true;
                o.copy = true;
                std::cerr << e.what() << "\nTrying " << (o.skb ? "skb" : "native")
                          << " / copy before READY\n";
            }
        }
        auto &net = *connection;
        std::cout << "AF_XDP " << (net.zero ? "zero-copy" : "copy") << " / "
                  << (o.skb ? "skb" : "native") << " / queue " << o.queue << " / CPU " << o.cpu
                  << " / diagnostics " << o.diagnose << '\n';
        // Временный запрос низкой задержки выхода CPU из сна.
        const int qos = open("/dev/cpu_dma_latency", O_RDWR | O_CLOEXEC);
        int32_t latency = 0;
        if (qos < 0 || write(qos, &latency, sizeof(latency)) != ssize_t(sizeof(latency)))
            std::cerr << "PM QoS unavailable; check CPU power settings manually\n";
        if (o.cpu < 0)
            std::cerr << "No CPU affinity: provide --cpu for the measured run\n";
        std::cout << "Node " << o.config.id << ", duration=" << o.config.seconds
                  << " s, payload=" << o.config.bytes << " B; waiting for ring...\n"
                  << std::flush;
        realtime(o);
        rusage before{}, after{};
        getrusage(RUSAGE_SELF, &before);
        std::string error;
        uint64_t forwarded = 0;
        try {
            if (o.config.id == 1)
                lab::coordinator(net, o.config, results, uint64_t(o.config.seconds) * 1000000000);
            else
                lab::participant(net, o.config, forwarded, &results.trace);
        } catch (const std::exception &e) {
            error = e.what();
            results.complete = false;
        }
        getrusage(RUSAGE_SELF, &after);
        // Служебное завершение находится за пределами измерений и RT-приоритета.
        normal();
        if (o.config.id == 1) {
            try {
                if (!lab::stop_all(net, o.config, uint32_t(results.used), !error.empty())) {
                    results.complete = false;
                    if (error.empty())
                        error = "STOP acknowledgement timeout";
                }
            } catch (const std::exception &e) {
                results.complete = false;
                if (error.empty())
                    error = e.what();
            }
        }
        net.detach();
        if (qos >= 0)
            close(qos);
        try {
            diagnostics(o, results.trace, net, before, after,
                        o.config.id == 1 ? results.used : forwarded, error);
        } catch (const std::exception &e) {
            if (error.empty())
                error = e.what();
        }
        if (o.config.id == 1)
            return save(o, results, error, before, after);
        std::cout << "Node " << o.config.id << " | forwarded=" << forwarded << " | "
                  << (error.empty() ? "STOP received" : error)
                  << "\nFull cycle timing and CSV are on node 1 only.\n";
        return error.empty() ? 0 : 1;
    } catch (const std::exception &e) {
        normal();
        std::cerr << "Error: " << e.what() << '\n';
        return 1;
    }
}

#endif // LAB_PROTOCOL_ONLY
