#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_WORKER_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_WORKER_HPP_INCLUDED

namespace mdbxc {
namespace sync {
namespace verified {

    /// \brief Caller-scheduled, bounded verified delivery including idle rounds.
    /// \details One invocation sends at most page_limit data envelopes per
    /// attempt. Retries are bounded and apply only to temporary transport/slot
    /// failures; a timeout may follow a committed apply. Every retry performs
    /// a new handshake. Proof traffic is bounded by retained history.
    /// \thread_safety Not thread-safe. Serialize polls and stop scheduling
    /// before destroying the endpoint, worker or transport.
    class Worker {
    public:
        /// \brief Configure one externally scheduled route without starting a thread.
        /// \param source Borrowed writer; must outlive the worker.
        /// \param target Expected receiver identity, never the source.
        /// \param peer Borrowed bounded transport; must outlive the worker.
        /// \param page_limit Maximum data pages per attempt.
        /// \param retries Maximum immediate retries, 0 to 3 inclusive.
        Worker(Node& source, const NodeId& target, Peer& peer,
               std::size_t page_limit = 64u, unsigned retries = 1u)
            : m_source(source), m_target(target), m_peer(peer),
              m_pages(page_limit), m_retries(retries) {
            require(page_limit && retries <= 3u, Status::Configuration,
                    "invalid MXVO delivery budget");
        }

        /// \brief Checks the route and processes one bounded batch.
        /// \return Last attempt. Stop scheduling on a non-transient error.
        Round run_once() {
            for (unsigned attempt = 0; ; ++attempt) {
                const auto result = m_source.dispatch(m_target, m_peer, m_pages);
                if (attempt == m_retries ||
                    (result.status != Status::Busy && result.status != Status::Transport)) return result;
            }
        }

    private:
        Node& m_source;
        NodeId m_target;
        Peer& m_peer;
        std::size_t m_pages;
        unsigned m_retries;
    };

} // namespace verified
} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_WORKER_HPP_INCLUDED
