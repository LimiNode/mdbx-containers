#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_BOUNDED_READ_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_BOUNDED_READ_HPP_INCLUDED

/// \file bounded_read.hpp
/// \brief Physical read limits and synchronous borrowed byte views for table reads.

namespace mdbxc {

    /// Storage errors remain MdbxException; user callback exceptions propagate.
    enum class ReadStatus {
        Complete, NotFound, Stopped, LimitExceeded, InvalidTransaction,
        IncompatibleTable, MalformedValue
    };

    /// Non-owning mapped data. Valid only for the duration of a read callback.
    struct MappedBytes {
        const unsigned char* data;
        std::size_t size;
    };

    /// Physical limits only. Decoded object size and custom codecs are not bounded.
    struct ReadLimits {
        std::size_t max_key_bytes = SIZE_MAX;
        std::size_t max_value_bytes = SIZE_MAX;
        std::size_t max_records = SIZE_MAX;
        std::size_t max_bytes = SIZE_MAX;
        std::size_t max_probes = SIZE_MAX;
    };

    struct ReadUsage {
        std::size_t probes = 0;         ///< Includes misses and range end checks.
        std::size_t records = 0;        ///< All admitted rows, even if filtered or malformed.
        std::size_t bytes = 0;          ///< Physical key + value bytes admitted.
        std::size_t decoded_records = 0; ///< Owning decode attempts, not user callback work.
        std::size_t decoded_bytes = 0;
    };

    /// Reuse across calls for a cumulative, fail-closed operation budget.
    class ReadBudget {
        friend class TransactionTable;
        template<class, class, class> friend class KeyValueTable;
    public:
        explicit ReadBudget(const ReadLimits& limits) : m_limits(limits) {}
        const ReadUsage& usage() const noexcept { return m_usage; }
        bool exhausted() const noexcept { return m_exhausted; }

    private:
        ReadLimits m_limits;
        ReadUsage m_usage;
        bool m_exhausted = false;

        bool refuse() noexcept {
            m_exhausted = true;
            return false;
        }

        bool probe() noexcept {
            if (m_exhausted || m_usage.probes >= m_limits.max_probes) return refuse();
            ++m_usage.probes;
            return true;
        }

        bool admit(std::size_t key, std::size_t value) noexcept {
            const auto remaining = m_limits.max_bytes - m_usage.bytes;
            if (m_exhausted || m_usage.records >= m_limits.max_records ||
                key > m_limits.max_key_bytes || value > m_limits.max_value_bytes ||
                key > remaining || value > remaining - key) return refuse();
            ++m_usage.records;
            m_usage.bytes += key + value;
            return true;
        }
    };

    namespace detail {
        // A scalar recursion guard, never a buffer or a borrowed native pointer.
        inline bool& bounded_read_in_progress() noexcept {
            static thread_local bool active = false;
            return active;
        }

        inline void reject_mapped_read_reentry() {
            if (bounded_read_in_progress()) {
                throw std::logic_error("Cannot mutate or finish a transaction during a mapped read");
            }
        }

        struct BoundedReadScope {
            BoundedReadScope() { bounded_read_in_progress() = true; }
            ~BoundedReadScope() { bounded_read_in_progress() = false; }
            BoundedReadScope(const BoundedReadScope&) = delete;
            BoundedReadScope& operator=(const BoundedReadScope&) = delete;
        };
    } // namespace detail

} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_BOUNDED_READ_HPP_INCLUDED
