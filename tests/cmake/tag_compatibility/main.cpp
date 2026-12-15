#include <mdbx_containers.hpp>
#include <mdbx_containers/AnyValueTable.hpp>
#include <mdbx_containers/KeyTable.hpp>

#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <type_traits>
#include <typeinfo>

namespace {

#ifdef MDBXC_HISTORIC_TAG
static_assert(std::is_empty<mdbxc::KeyTable<int, int>>::value, "Expected v1.0.1 placeholder");
#else
static_assert(!std::is_empty<mdbxc::KeyTable<int>>::value, "Expected key-set wrapper");
#endif

const std::string key("key\0x", 5), payload("hello\0\xff", 7);

std::string tagged_payload() {
    // Independent wire check: the default tag is implementation-defined.
    const std::string name = typeid(std::string).name();
    std::string frame("MDBXCAV1");
    const auto length = static_cast<std::uint32_t>(name.size());
    for (unsigned shift = 0; shift < 32; shift += 8) {
        frame.push_back(static_cast<char>((length >> shift) & 0xffu));
    }
    return frame + name + payload;
}

#if __cplusplus >= 201703L
int config() {
    mdbxc::Config named;
    named.read_only = true;
    if (!named.read_only) return 1;
#ifndef MDBXC_HISTORIC_TAG
    if (named.max_dupsort_value_size != -1) return 1;
#endif
    // A v1.0.1 positional initializer. Never pass this example to Connection.
    const mdbxc::Config cfg{"never-open", -1, -1, -1, 16777216, 16777216, 0, 0, 8, true};
    std::cout << "read_only=" << cfg.read_only;
#ifdef MDBXC_HISTORIC_TAG
    std::cout << '\n';
#else
    std::cout << " max_dupsort_value_size=" << cfg.max_dupsort_value_size << '\n';
    if (!cfg.read_only && cfg.max_dupsort_value_size == 1) return 12;
#endif
    return cfg.read_only ? 0 : 1;
}
#endif

int probe(bool write, const std::string& kind) {
    mdbxc::Config cfg;
    cfg.pathname = "values.mdbx";
    cfg.max_dbs = 8;
    const auto conn = mdbxc::Connection::create(cfg);
    const auto flags = write ? MDBX_CREATE : MDBX_DB_DEFAULTS;
    std::string result;
    if (kind == "map") {
        mdbxc::KeyValueTable<std::string, std::string> rows(conn, "records", flags);
        if (write && !rows.insert(key, payload)) return 3;
        result = rows.at(key);
    } else {
        const bool tagged = kind == "tagged";
        if (!tagged && kind != "untagged") return 2;
        mdbxc::AnyValueTable<std::string> values(conn, "values", flags);
        values.set_type_tag_check(tagged);
        if (write) values.set<std::string>(key, payload);
        try {
            result = values.get<std::string>(key);
        } catch (const std::bad_cast&) {
            // Distinguish the raw v1.0.1 payload from unrelated decode errors.
            if (write || !tagged) throw;
            values.set_type_tag_check(false);
            if (values.get<std::string>(key) != payload) throw;
            std::cout << "bad_cast; raw bytes equal the original payload\n";
            return 10;
        }
    }
    std::cout << "got " << result.size() << " bytes; expected " << payload.size() << '\n';
    if (!write && kind == "tagged" && result == tagged_payload()) return 11;
    return result == payload ? 0 : 4;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    try {
        const std::string action(argv[1]);
#if __cplusplus >= 201703L
        if (action == "check" && std::string(argv[2]) == "config") return config();
#endif
        if (action != "read" && action != "write") return 2;
        return probe(action == "write", argv[2]);
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
