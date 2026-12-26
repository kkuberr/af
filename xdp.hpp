#pragma once

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <linux/bpf.h>
#include <linux/if_link.h>
#include <linux/if_xdp.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "lab.hpp"

namespace driver {
using lab::require;

extern volatile sig_atomic_t stopped;
uint64_t now_ns();
void relax_cpu();
void syscall_ok(int rc, const char *what);

struct Fd {
    int fd = -1;
    Fd() = default;
    Fd(const Fd &) = delete;
    ~Fd() { reset(); }
    void reset() {
        if (fd >= 0)
            close(fd);
        fd = -1;
    }
};

inline int bpf(enum bpf_cmd op, union bpf_attr &a) {
    return int(syscall(SYS_bpf, op, &a, sizeof(a)));
}

// Простой XDP-фильтр из инструкций Linux. Нет внешнего загрузчика или файла .o.
// Проверяем границы, EtherType, magic и номер опыта. В DATA нужен только предшественник.
// Всё остальное, в том числе ARP, IP и SSH, идёт обычным путём XDP_PASS.
inline void attach(const Options &o, unsigned ifindex, Fd &map, Fd &link) {
    union bpf_attr a{};
    a.map_type = BPF_MAP_TYPE_XSKMAP;
    a.key_size = a.value_size = 4;
    a.max_entries = 1;
    map.fd = bpf(BPF_MAP_CREATE, a);
    syscall_ok(map.fd, "XSKMAP");
    std::vector<bpf_insn> code;
    std::vector<size_t> pass;
    auto emit = [&](uint8_t op, int dst, int src, int off, int32_t imm) {
        bpf_insn i{};
        i.code = op;
        i.dst_reg = dst;
        i.src_reg = src;
        i.off = off;
        i.imm = imm;
        code.push_back(i);
    };
    auto skip = [&](uint8_t op, int dst, int src, int32_t imm) {
        pass.push_back(code.size());
        emit(op, dst, src, 0, imm);
    };
    constexpr int ld = BPF_LDX | BPF_MEM | BPF_W, mov = BPF_ALU64 | BPF_MOV;
    emit(ld, 2, 1, offsetof(xdp_md, data), 0);
    emit(ld, 3, 1, offsetof(xdp_md, data_end), 0);
    emit(mov | BPF_X, 4, 2, 0, 0);
    emit(BPF_ALU64 | BPF_ADD | BPF_K, 4, 0, 0, lab::Payload);
    skip(BPF_JMP | BPF_JGT | BPF_X, 4, 3, 0);
    emit(ld, 4, 1, offsetof(xdp_md, rx_queue_index), 0);
    skip(BPF_JMP | BPF_JNE | BPF_K, 4, 0, o.queue);
    auto match16 = [&](int off, uint16_t value) {
        emit(BPF_LDX | BPF_MEM | BPF_H, 4, 2, off, 0);
        skip(BPF_JMP | BPF_JNE | BPF_K, 4, 0, htons(value));
    };
    match16(12, lab::EtherType);
    match16(14, 0x4c41);
    match16(16, 0x4258);
    match16(22, o.config.run >> 16);
    match16(24, o.config.run & 65535);
    emit(ld, 4, 2, 26, 0);
    emit(BPF_JMP | BPF_JNE | BPF_K, 4, 0, 2, htonl(lab::Data));
    emit(ld, 4, 2, 30, 0);
    skip(BPF_JMP | BPF_JNE | BPF_K, 4, 0,
         htonl(o.config.id == 1 ? o.config.nodes : o.config.id - 1));
    emit(BPF_LD | BPF_DW | BPF_IMM, 1, BPF_PSEUDO_MAP_FD, 0, map.fd);
    emit(0, 0, 0, 0, 0);
    emit(mov | BPF_K, 2, 0, 0, 0);
    emit(mov | BPF_K, 3, 0, 0, XDP_PASS);
    emit(BPF_JMP | BPF_CALL, 0, 0, 0, BPF_FUNC_redirect_map);
    emit(BPF_JMP | BPF_EXIT, 0, 0, 0, 0);
    for (auto at : pass)
        code[at].off = int16_t(code.size() - at - 1);
    emit(mov | BPF_K, 0, 0, 0, XDP_PASS);
    emit(BPF_JMP | BPF_EXIT, 0, 0, 0, 0);

    a = {};
    a.prog_type = BPF_PROG_TYPE_XDP;
    a.insn_cnt = code.size();
    a.insns = uintptr_t(code.data());
    a.license = uintptr_t("GPL");
    std::strcpy(a.prog_name, "lab_ring");
    std::vector<char> log(65536);
    a.log_buf = uintptr_t(log.data());
    a.log_size = log.size();
    a.log_level = 1;
    Fd prog;
    prog.fd = bpf(BPF_PROG_LOAD, a);
    if (prog.fd < 0) {
        const int e = errno;
        throw std::runtime_error(std::string("XDP filter: ") + strerror(e) + " " + log.data());
    }
    a = {};
    a.link_create.prog_fd = prog.fd;
    a.link_create.target_ifindex = ifindex;
    a.link_create.attach_type = BPF_XDP;
    a.link_create.flags = o.skb ? XDP_FLAGS_SKB_MODE : XDP_FLAGS_DRV_MODE;
    link.fd = bpf(BPF_LINK_CREATE, a);
    syscall_ok(link.fd, "XDP link (check driver and existing XDP, try --mode copy --xdp skb)");
}

// Одна сторона каждой очереди принадлежит ядру, вторая — одному потоку программы.
// Публикация индекса после дескриптора и чтение индекса до дескриптора.
template <class T> struct Ring {
    void *base = MAP_FAILED;
    size_t size = 0;
    uint32_t *prod = nullptr, *cons = nullptr, *flags = nullptr;
    T *items = nullptr;
    unsigned mask = 0;
    ~Ring() {
        if (base != MAP_FAILED)
            munmap(base, size);
    }
    void init(int fd, uint64_t offset, const xdp_ring_offset &r, unsigned n) {
        size = r.desc + n * sizeof(T);
        base = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                    off_t(offset));
        if (base == MAP_FAILED)
            syscall_ok(-1, "mmap XDP queue");
        auto ptr = [&](uint64_t off) { return static_cast<uint8_t *>(base) + off; };
        prod = reinterpret_cast<uint32_t *>(ptr(r.producer));
        cons = reinterpret_cast<uint32_t *>(ptr(r.consumer));
        flags = reinterpret_cast<uint32_t *>(ptr(r.flags));
        items = reinterpret_cast<T *>(ptr(r.desc));
        mask = n - 1;
    }
    uint32_t produced() const { return __atomic_load_n(prod, __ATOMIC_ACQUIRE); }
    uint32_t consumed() const { return __atomic_load_n(cons, __ATOMIC_ACQUIRE); }
    void push(uint32_t n) { __atomic_store_n(prod, n, __ATOMIC_RELEASE); }
    void pop(uint32_t n) { __atomic_store_n(cons, n, __ATOMIC_RELEASE); }
    bool wake() const { return __atomic_load_n(flags, __ATOMIC_ACQUIRE) & XDP_RING_NEED_WAKEUP; }
    T &operator[](uint32_t i) { return items[i & mask]; }
};

class Xdp {
    static constexpr unsigned Chunk = 4096, N = 2048, Fill = 4096, FillCapacity = 2 * Fill,
                              Count = Fill + N;
    static constexpr size_t Size = size_t(Count) * Chunk;
    static constexpr uint64_t None = UINT64_MAX;
    struct Memory {
        uint8_t *p = nullptr;
        ~Memory() { free(p); }
    } mem;
    Ring<xdp_desc> rx, tx;
    Ring<uint64_t> fq, cq;
    Fd sock, map, link;
    std::array<uint64_t, N> spare{};
    uint32_t available = 0, rxPos = 0, txPos = 0, fillPos = 0, cqPos = 0;
    uint64_t held = None;
    std::array<uint8_t, 6> mac{};
    uint32_t steps = 0;
    uint64_t timeout;
    void refill(uint64_t a) {
        // Linux может опубликовать RX раньше нового индекса потребителя FILL.
        // В очереди 8192 места, одновременно выдаём только 4096 буферов.
        if (fillPos - fq.consumed() >= FillCapacity) {
            ++fillWaits;
            const auto start = now();
            while (fillPos - fq.consumed() >= FillCapacity) {
                require(!interrupted() && now() - start < timeout, "FILL consumer stalled");
                relax_cpu();
            }
        }
        fq[fillPos++] = a & ~(uint64_t(Chunk) - 1);
        fq.push(fillPos);
    }
    void reap() {
        const auto end = cq.produced();
        if (cqPos == end)
            return;
        do {
            auto a = cq[cqPos++];
            require(a < Size && available < N, "Invalid TX completion");
            spare[available++] = a & ~(uint64_t(Chunk) - 1);
        } while (cqPos != end);
        cq.pop(cqPos);
    }
    void kick() {
        if (txPos == cqPos || !tx.wake())
            return;
        ++kicks;
        auto ret = sendto(sock.fd, nullptr, 0, MSG_DONTWAIT, nullptr, 0);
        if (ret < 0) {
            if (errno != EAGAIN && errno != EBUSY && errno != ENOBUFS && errno != EINTR)
                syscall_ok(-1, "TX wakeup");
            ++retry;
        }
    }
    void space() {
        if (available && txPos - tx.consumed() < N)
            return;
        ++stalls;
        uint64_t t = now();
        do {
            reap();
            kick();
            require(!interrupted() && now() - t < timeout, "TX queue stalled");
            relax_cpu();
        } while (!available || txPos - tx.consumed() >= N);
    }

  public:
    uint64_t kicks = 0, retry = 0, stalls = 0, polls = 0, fillWaits = 0;
    bool zero = false;
    explicit Xdp(const Options &o) : timeout(o.config.timeout_ns) {
        const unsigned idx = if_nametoindex(o.iface.c_str());
        require(idx > 0, "Unknown Ethernet interface");
        Fd ctl;
        ctl.fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        syscall_ok(ctl.fd, "control socket");
        ifreq req{};
        std::memcpy(req.ifr_name, o.iface.c_str(), o.iface.size() + 1);
        syscall_ok(ioctl(ctl.fd, SIOCGIFHWADDR, &req), "MAC");
        require(req.ifr_hwaddr.sa_family == 1, "Expected Ethernet interface");
        std::memcpy(mac.data(), req.ifr_hwaddr.sa_data, 6);
        syscall_ok(ioctl(ctl.fd, SIOCGIFMTU, &req), "MTU");
        require(req.ifr_mtu >= int(lab::Header + o.config.bytes), "MTU too small");
        void *area = nullptr;
        require(posix_memalign(&area, sysconf(_SC_PAGESIZE), Size) == 0, "UMEM allocation");
        mem.p = static_cast<uint8_t *>(area);
        memset(mem.p, 0, Size);
        attach(o, idx, map, link);
        sock.fd = socket(AF_XDP, SOCK_RAW | SOCK_CLOEXEC, 0);
        syscall_ok(sock.fd, "AF_XDP socket");
        xdp_umem_reg u{};
        u.addr = uintptr_t(mem.p);
        u.len = Size;
        u.chunk_size = Chunk;
        syscall_ok(setsockopt(sock.fd, SOL_XDP, XDP_UMEM_REG, &u, sizeof(u)), "UMEM registration");
        auto configure = [&](int option, uint32_t n) {
            syscall_ok(setsockopt(sock.fd, SOL_XDP, option, &n, sizeof(n)), "configure XDP queue");
        };
        configure(XDP_UMEM_FILL_RING, FillCapacity);
        configure(XDP_UMEM_COMPLETION_RING, N);
        configure(XDP_RX_RING, N);
        configure(XDP_TX_RING, N);
        xdp_mmap_offsets offsets{};
        socklen_t len = sizeof(offsets);
        syscall_ok(getsockopt(sock.fd, SOL_XDP, XDP_MMAP_OFFSETS, &offsets, &len), "XDP offsets");
        require(len == sizeof(offsets), "Unsupported Linux XDP ABI");
        fq.init(sock.fd, XDP_UMEM_PGOFF_FILL_RING, offsets.fr, FillCapacity);
        cq.init(sock.fd, XDP_UMEM_PGOFF_COMPLETION_RING, offsets.cr, N);
        tx.init(sock.fd, XDP_PGOFF_TX_RING, offsets.tx, N);
        rx.init(sock.fd, XDP_PGOFF_RX_RING, offsets.rx, N);
        for (unsigned i = 0; i < Fill; ++i)
            fq[fillPos++] = uint64_t(i) * Chunk;
        fq.push(fillPos);
        for (unsigned i = Fill; i < Count; ++i)
            spare[available++] = uint64_t(i) * Chunk;
        sockaddr_xdp sa{};
        sa.sxdp_family = AF_XDP;
        sa.sxdp_ifindex = idx;
        sa.sxdp_queue_id = o.queue;
        sa.sxdp_flags = XDP_USE_NEED_WAKEUP | (o.copy ? XDP_COPY : XDP_ZEROCOPY);
        syscall_ok(bind(sock.fd, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)),
                   "AF_XDP bind (check queue, try --mode copy or --mode copy --xdp skb)");
        xdp_options opt{};
        len = sizeof(opt);
        syscall_ok(getsockopt(sock.fd, SOL_XDP, XDP_OPTIONS, &opt, &len), "XDP options");
        zero = opt.flags & XDP_OPTIONS_ZEROCOPY;
        require(o.copy != zero, "Unexpected XDP transfer mode");
        uint32_t key = 0;
        union bpf_attr a{};
        a.map_fd = map.fd;
        a.key = uintptr_t(&key);
        a.value = uintptr_t(&sock.fd);
        syscall_ok(bpf(BPF_MAP_UPDATE_ELEM, a), "Activate XSKMAP");
    }
    Xdp(const Xdp &) = delete;
    uint64_t now() const { return now_ns(); }
    bool interrupted() const { return stopped != 0; }
    void idle() {
        relax_cpu();
        if ((++steps & 31) != 0)
            return;
        if (txPos != cqPos) {
            reap();
            kick();
        }
        if (fq.wake()) {
            pollfd f{sock.fd, POLLIN, 0};
            ++polls;
            if (poll(&f, 1, 0) < 0 && errno != EINTR)
                syscall_ok(-1, "RX wakeup");
        }
    }
    // Координатор формирует блок прямо в ещё не опубликованном свободном
    // буфере. Если свободных нет, ожидание останется внутри замера в send().
    void begin_frame(lab::Frame &p) {
        p.data = available ? mem.p + spare[available - 1] : p.storage.data();
    }
    void release() {
        if (held != None) {
            refill(held);
            held = None;
        }
    }
    bool receive(lab::Frame &p) {
        release();
        if (rxPos == rx.produced())
            return false;
        const auto d = rx[rxPos++];
        rx.pop(rxPos);
        require(d.options == 0 && d.addr < Size && d.len <= Chunk - (d.addr % Chunk),
                "Invalid RX frame");
        held = d.addr;
        p.data = mem.p + held;
        p.length = d.len;
        return true;
    }
    void send(const lab::Frame &p) {
        space();
        // При пересылке передаём этот же буфер в TX. Карте даём другой
        // свободный буфер. Исходный вернётся в пул только через COMPLETION.
        const bool forward = held != None && p.data == mem.p + held;
        uint64_t a = forward ? held : spare[--available];
        if (forward) {
            held = None;
            refill(spare[--available]);
        } else if (mem.p + a != p.data)
            std::memcpy(mem.p + a, p.data, p.length);
        std::memcpy(mem.p + a + 6, mac.data(), 6);
        tx[txPos++] = {a, p.length, 0};
        tx.push(txPos);
        kick();
    }
    void detach() { link.reset(); }
    void statistics(std::ostream &log) const {
        xdp_statistics stats{};
        socklen_t len = sizeof(stats);
        if (getsockopt(sock.fd, SOL_XDP, XDP_STATISTICS, &stats, &len) == 0) {
            log << "rx_dropped=" << stats.rx_dropped
                << "\nrx_invalid_descs=" << stats.rx_invalid_descs
                << "\ntx_invalid_descs=" << stats.tx_invalid_descs
                << "\nrx_ring_full=" << stats.rx_ring_full
                << "\nrx_fill_empty=" << stats.rx_fill_ring_empty_descs << '\n';
        }
    }
};
} // namespace driver
