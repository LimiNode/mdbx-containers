// Fixture generator. Never linked to the exporter or to the current headers.
#include <mdbx_containers.hpp>
#include <mdbx_containers/AnyValueTable.hpp>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using U32 = std::uint32_t;
using I32 = std::int32_t;
using Conn = std::shared_ptr<mdbxc::Connection>;

void require(bool ok) {
    if (!ok) throw std::runtime_error("historical fixture mismatch");
}

template<class Key>
void integers(const Conn& conn) {
    mdbxc::KeyValueTable<Key, U32> rows(conn, "rows");
    auto writer = conn->transaction();
    require(rows.insert(Key(0), 111, writer));
    require(rows.insert((std::numeric_limits<Key>::min)(), 222, writer));
    require(rows.insert((std::numeric_limits<Key>::max)(), 333, writer));
    require(rows.insert(Key(-1), 111, writer));
    require(rows.insert(Key(1), UINT32_MAX, writer));
    writer.commit();
}

void write(const std::string& kind, const Conn& conn) {
    if (kind == "i16") integers<std::int16_t>(conn);
    else if (kind == "i32") integers<I32>(conn);
    else if (kind == "i64") integers<std::int64_t>(conn);
    else if (kind == "long") integers<long>(conn);
    else if (kind == "size") {
        mdbxc::KeyValueTable<std::size_t, U32> rows(conn, "rows");
        require(rows.insert((std::numeric_limits<std::size_t>::max)(), 77));
    } else if (kind == "wrong-width") {
        mdbxc::KeyValueTable<I32, std::uint64_t> rows(conn, "rows");
        require(rows.insert(0, 123));
    } else if (kind == "empty") {
        mdbxc::KeyValueTable<I32, U32> rows(conn, "rows");
    } else if (kind == "f64" || kind == "zeros" || kind == "nan") {
        mdbxc::KeyValueTable<double, U32> rows(conn, "rows");
        if (kind == "nan") {
            require(rows.insert(std::numeric_limits<double>::quiet_NaN(), 13));
        } else {
            require(rows.insert(-0.0, 7));
            if (kind == "zeros") require(rows.insert(+0.0, 8));
            else {
                require(rows.insert(-123.25, 99));
                require(rows.insert(0.125, 23));
            }
        }
    } else if (kind == "any" || kind == "any-requested-tag") {
        // v1.0.1 accepted the toggle, but did not yet write a tag.
        mdbxc::AnyValueTable<I32> rows(conn, "rows");
        rows.set_type_tag_check(kind == "any-requested-tag");
        rows.set<U32>(1, 123);
        rows.set_type_tag_check(false);
        require(rows.get<U32>(1) == 123);
    } else if (kind == "extra") {
        mdbxc::KeyValueTable<I32, U32> rows(conn, "rows"), index(conn, "other");
    } else if (kind == "dupsort" || kind == "rank" || kind == "sequence" || kind == "canary") {
        auto writer = conn->transaction();
        auto* txn = writer.handle();
        const auto flags = kind == "rank" ? MDBX_DB_DEFAULTS :
                           kind == "dupsort" ? MDBX_INTEGERKEY | MDBX_DUPSORT : MDBX_INTEGERKEY;
        MDBX_dbi dbi;
        mdbxc::check_mdbx(mdbx_dbi_open(txn, "rows", flags | MDBX_CREATE, &dbi), "create fixture");
        if (kind == "canary") {
            MDBX_canary canary = {};
            canary.x = 5;
            mdbxc::check_mdbx(mdbx_canary_put(txn, &canary), "write canary");
        } else if (kind == "sequence") {
            mdbxc::check_mdbx(mdbx_dbi_sequence(txn, dbi, nullptr, 7), "advance sequence");
        } else {
            const U32 rank = 32768; // Not a sign-extended int16_t.
            U32 payload = 2;
            auto key = mdbxc::SerializeScratch::view(&rank, sizeof(rank));
            auto data = mdbxc::SerializeScratch::view(&payload, sizeof(payload));
            mdbxc::check_mdbx(mdbx_put(txn, dbi, &key, &data, MDBX_UPSERT), "first raw row");
            if (kind == "dupsort") {
                payload = 8;
                mdbxc::check_mdbx(mdbx_put(txn, dbi, &key, &data, MDBX_UPSERT), "duplicate key");
            }
        }
        writer.commit();
    } else throw std::runtime_error("unknown fixture");
}
} // namespace

int main(int argc, char** argv) {
    require(argc == 3);
    mdbxc::Config cfg;
    cfg.pathname = argv[2];
    cfg.page_size = 4096;
    cfg.growth_step = 1024 * 1024;
    auto conn = mdbxc::Connection::create(cfg);
    write(argv[1], conn);
    conn->disconnect();
    std::cout << (sizeof(long) == 8 ? "LE-LP64" : "LE-LLP64") << '\n';
}
