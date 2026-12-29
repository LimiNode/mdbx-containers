#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_STORED_KEY_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_STORED_KEY_HPP_INCLUDED

namespace mdbxc {
namespace dbi_detail {

    // Resolve in the actual writer, after any callbacks or earlier bulk
    // mutations. Never pass a borrowed page pointer across a mutation.
    inline bool different_representative(MDBX_txn* txn, MDBX_dbi dbi,
                                         const MDBX_val& requested, MDBX_val& stored) {
        stored = requested;
        MDBX_val value;
        const int rc = mdbx_get_ex(txn, dbi, &stored, &value, nullptr);
        if (rc == MDBX_NOTFOUND) return false;
        check_mdbx(rc, "Resolve physical key");
        return requested.iov_len != stored.iov_len ||
               (stored.iov_len && std::memcmp(requested.iov_base, stored.iov_base, stored.iov_len) != 0);
    }

    inline MDBX_val own_key(const MDBX_val& stored, SerializeScratch& owner) {
        return stored.iov_len && stored.iov_len <= sizeof(owner.inline_buffer)
            ? owner.view_small_copy(stored.iov_base, stored.iov_len)
            : owner.view_copy(stored.iov_base, stored.iov_len);
    }

    inline void preserve_key(MDBX_txn* txn, MDBX_dbi dbi, MDBX_val& key, SerializeScratch& owner) {
        MDBX_val stored;
        if (different_representative(txn, dbi, key, stored)) key = own_key(stored, owner);
    }

} // namespace dbi_detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_STORED_KEY_HPP_INCLUDED
