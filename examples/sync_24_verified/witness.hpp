#pragma once
#ifndef MDBX_CONTAINERS_HEADER_EXAMPLES_SYNC_24_VERIFIED_WITNESS_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_EXAMPLES_SYNC_24_VERIFIED_WITNESS_HPP_INCLUDED

#include <mdbx_containers/sync/verified.hpp>
#include <mdbx_containers/sync/protocol.hpp>

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <system_error>
#include <thread>

// POSIX, one trusted local host, private directory. This is intentionally
// outside the MDBX files. Do not copy it with a node, expose it to peers,
// place it on shared network storage or use it for leader election.
namespace sample {

namespace vo = mdbxc::sync::verified;
using vo::Scope;
using vo::Bytes;
using mdbxc::sync::NodeId;

inline void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

inline void system_check(bool ok, const char* message) {
    if (!ok) throw std::system_error(errno, std::generic_category(), message);
}

struct File {
    const int fd;
    explicit File(int handle) : fd(handle) { system_check(handle >= 0, "witness open"); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { ::close(fd); }
};

inline Bytes number(std::uint64_t n) {
    Bytes out;
    mdbxc::sync::detail::append_u64_le(out, n);
    return out;
}

inline std::uint64_t integer(const Bytes& data) {
    check(data.size() == 8u, "invalid witness counter");
    return mdbxc::sync::detail::read_u64_le(data.data());
}

inline Bytes identity(const Scope& scope) {
    Bytes out{'M','X','W','1'};
    for (const auto* id : {&scope.db, &scope.origin, &scope.partition, &scope.incarnation})
        out.insert(out.end(), id->begin(), id->end());
    mdbxc::sync::detail::append_u64_le(out, scope.epoch);
    return out;
}

class Directory {
public:
    explicit Directory(const std::string& path)
        : m_file(::open(path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW)) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (::flock(m_file.fd, LOCK_EX | LOCK_NB) != 0) {
            system_check(errno == EWOULDBLOCK || errno == EINTR, "witness flock");
            if (std::chrono::steady_clock::now() >= until)
                throw vo::Error(vo::Status::Busy, "witness contention");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    Bytes load(const std::string& name, std::size_t limit, bool optional = false) const {
        const auto fd = ::openat(m_file.fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (optional && fd < 0 && errno == ENOENT) return {};
        File in(fd);
        struct stat st{};
        system_check(::fstat(fd, &st) == 0, "witness stat");
        check(S_ISREG(st.st_mode) && st.st_size > 0 &&
              static_cast<std::uint64_t>(st.st_size) <= limit, "invalid witness record length");
        Bytes bytes(static_cast<std::size_t>(st.st_size));
        std::size_t pos = 0;
        while (pos < bytes.size()) {
            const auto n = ::read(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            system_check(n > 0, "short witness read");
            pos += static_cast<std::size_t>(n);
        }
        return bytes;
    }

    void store(const std::string& name, const Bytes& data, bool immutable = false) {
        const char* staged = immutable ? name.c_str() : ".next";
        const int flags = O_CREAT | O_WRONLY | O_CLOEXEC | O_NOFOLLOW |
            (immutable ? O_EXCL : O_TRUNC);
        File out(::openat(m_file.fd, staged, flags, 0600));
        std::size_t pos = 0;
        while (pos < data.size()) {
            const auto n = ::write(out.fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            system_check(n > 0, "short witness write");
            pos += static_cast<std::size_t>(n);
        }
        system_check(::fsync(out.fd) == 0, "witness sync");
        if (!immutable)
            system_check(::renameat(m_file.fd, staged, m_file.fd, name.c_str()) == 0,
                         "witness publish");
        system_check(::fsync(m_file.fd) == 0, "witness directory sync");
    }

private:
    File m_file;
};

class Witness : public vo::Authority {
public:
    Witness(const std::string& path, const Scope& scope)
        : m_path(path), m_scope(scope) {}

    void provision() const {
        system_check(::mkdir(m_path.c_str(), 0700) == 0, "provision new witness");
        Directory dir(m_path);
        dir.store("tail", number(0), true);
        dir.store("scope", identity(m_scope), true);
    }

    void revoke() const {
        Directory dir(m_path);
        check(dir.load("scope", 80) == identity(m_scope), "foreign authority");
        dir.store("revoked", number(m_scope.epoch), true);
    }

    std::unique_ptr<Lease> acquire() override {
        return std::unique_ptr<Lease>(new Guard(*this));
    }

private:
    class Guard : public Lease {
        Directory m_dir;
        Scope m_scope;
    public:
        explicit Guard(const Witness& w) : m_dir(w.m_path), m_scope(w.m_scope) {
            vo::require(m_dir.load("scope", 80) == identity(m_scope) &&
                        m_dir.load("revoked", 8, true).empty(),
                        vo::Status::Fenced, "wrong or revoked authority");
        }

        Scope scope() const override { return m_scope; }

        std::uint64_t tail() const override { return integer(m_dir.load("tail", 8)); }

        Bytes read(std::uint64_t i) const override {
            check(i && i <= tail(), "missing witness envelope");
            return m_dir.load("entry." + std::to_string(i),
                              mdbxc::sync::CodecBounds().max_transport_message_bytes);
        }

        void record(std::uint64_t i, const Bytes& envelope) override {
            check(i && i == tail() + 1, "witness sequence gap");
            m_dir.store("entry." + std::to_string(i), envelope, true);
            m_dir.store("tail", number(i));
        }

        NodeId owner(const NodeId& node) const override {
            const auto bytes = m_dir.load("owner." + vo::hex_id(node), 16, true);
            if (bytes.empty()) return NodeId{};
            check(bytes.size() == 16u, "bad owner length");
            return mdbxc::sync::make_node_id(bytes.data());
        }

        void claim(const NodeId& node, const NodeId& nonce) override {
            m_dir.store("owner." + vo::hex_id(node), Bytes(nonce.begin(), nonce.end()));
        }

        std::uint64_t floor(const NodeId& node) const override {
            const auto bytes = m_dir.load("floor." + vo::hex_id(node), 8, true);
            return bytes.empty() ? 0u : integer(bytes);
        }

        void confirm(const NodeId& node, std::uint64_t i) override {
            check(i >= floor(node) && i <= tail(), "receiver floor moved backwards");
            m_dir.store("floor." + vo::hex_id(node), number(i));
        }

        void acknowledge(const NodeId& node, const NodeId& attempt,
                         std::uint64_t through, bool published) override {
            m_dir.store("receipt." + vo::hex_id(node), receipt(node, attempt, through, published));
        }

        bool matches(const NodeId& node, const NodeId& attempt,
                     std::uint64_t through, bool published) const override {
            return m_dir.load("receipt." + vo::hex_id(node), 41, true) ==
                receipt(node, attempt, through, published);
        }

    private:
        Bytes receipt(const NodeId& node, const NodeId& attempt,
                      std::uint64_t through, bool published) const {
            auto out = number(through);
            const auto session = owner(node);
            out.insert(out.end(), session.begin(), session.end());
            out.insert(out.end(), attempt.begin(), attempt.end());
            out.push_back(published ? 1u : 0u);
            return out;
        }
    };

    std::string m_path;
    Scope m_scope;
};

} // namespace sample
#endif // MDBX_CONTAINERS_HEADER_EXAMPLES_SYNC_24_VERIFIED_WITNESS_HPP_INCLUDED
