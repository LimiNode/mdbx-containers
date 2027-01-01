#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_KEY_RANGE_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_KEY_RANGE_HPP_INCLUDED

namespace mdbxc {
namespace detail {

    // The table admits the transaction. Open a cursor before the first
    // mdbx_cmp so this DBI is valid even on first access in that transaction.
    template<bool SafeIntegerKey, bool FirstOnly = false, class Key>
    inline std::size_t count_key_range(MDBX_txn* txn, MDBX_dbi dbi,
                                       const Key& from, const Key& to, const char* error) {
        SerializeScratch lower, upper;
        MDBX_val key = serialize_key<SafeIntegerKey>(from, lower);
        MDBX_val last = serialize_key<SafeIntegerKey>(to, upper);
        MdbxCursorGuard cursor;
        check_mdbx(mdbx_cursor_open(txn, dbi, cursor.out()), "Failed to open MDBX cursor");
        if (mdbx_cmp(txn, dbi, &key, &last) > 0) return 0;

        MDBX_val value;
        std::size_t count = 0;
        int rc = mdbx_cursor_get(cursor.get(), &key, &value, MDBX_SET_RANGE);
        while (rc == MDBX_SUCCESS) {
            if (mdbx_cmp(txn, dbi, &key, &last) > 0) return count;
            if (FirstOnly) return 1;
            ++count;
            // Count physical pairs, including every duplicate in a DUPSORT DBI.
            rc = mdbx_cursor_get(cursor.get(), &key, &value, MDBX_NEXT);
        }
        if (rc != MDBX_NOTFOUND) check_mdbx(rc, error);
        return count;
    }

    template<bool SafeIntegerKey, class Key>
    inline bool contains_key_range(MDBX_txn* txn, MDBX_dbi dbi, const Key& from, const Key& to) {
        return count_key_range<SafeIntegerKey, true>(
            txn, dbi, from, to, "Failed to seek range for contains") != 0;
    }

} // namespace detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_KEY_RANGE_HPP_INCLUDED
