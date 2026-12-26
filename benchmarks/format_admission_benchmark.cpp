/// \file format_admission_benchmark.cpp
/// \brief Compare local descriptor costs. Run once in a fresh scratch directory.
/// Native operations model a side DBI, not a proposed format or library implementation.
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/MetadataTable.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using Rows = mdbxc::KeyValueTable<std::uint32_t, std::uint32_t>;
using Map = mdbxc::KeyValueTable<std::string, std::string>;
using Meta = mdbxc::MetadataTable;
using Conn = std::shared_ptr<mdbxc::Connection>;
using Tx = mdbxc::Transaction;
constexpr auto reader_mode = mdbxc::TransactionMode::READ_ONLY;
constexpr unsigned count = 32;
constexpr unsigned batch = 32;
constexpr int repeats = 11;
constexpr int loops = 8192;
constexpr unsigned descriptor_bytes = 128;
enum Mode { base, service, metadata, manifest, cached };
constexpr int modes = cached + 1;
const char* const labels[] = {"base", "native", "metadata", "app_map", "ram"};
const char* const side = "descriptor_cost";

void check(bool is_valid) {
    if (!is_valid) throw std::runtime_error("invalid control or descriptor");
}

double ns(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::nano>(b - a).count();
}

MDBX_val view(const std::string& value) {
    MDBX_val result;
    result.iov_base = const_cast<char*>(value.data());
    result.iov_len = value.size();
    return result;
}

struct Work {
    std::vector<std::string> m_names, m_formats;
    Work() {
        for (unsigned i = 0; i < count; ++i) {
            m_names.push_back("rows_" + std::to_string(1000 + i));
            m_formats.push_back(m_names.back() + std::string(descriptor_bytes - m_names.back().size(), 'x'));
        }
    }
};

struct Evidence {
    Mode m_mode;
    MDBX_dbi m_dbi{};
    std::unique_ptr<Meta> m_meta;
    std::unique_ptr<Map> m_map;
    std::unordered_map<std::string, std::string> m_memory;

    Evidence(Mode m, const Conn& c, bool is_new) : m_mode(m) {
        const auto flags = is_new ? MDBX_CREATE : MDBX_DB_DEFAULTS;
        if (m_mode == service) {
            // Stand-in only. This DBI is NOT a reserved or trusted library table.
            auto t = c->transaction(is_new ? mdbxc::TransactionMode::WRITABLE : reader_mode);
            mdbxc::check_mdbx(mdbx_dbi_open(t.handle(), side, flags, &m_dbi), "side DBI");
            t.commit();
        } else if (m_mode == metadata) {
            m_meta.reset(new Meta(c, side, flags));
        } else if (m_mode == manifest) {
            m_map.reset(new Map(c, side, flags));
        } else if (m_mode == cached) {
            m_memory.reserve(count);
        }
    }

    void put(const Tx& t, const std::string& k, const std::string& v) {
        switch (m_mode) {
        case service: {
            MDBX_val key = view(k), value = view(v);
            mdbxc::check_mdbx(mdbx_put(t.handle(), m_dbi, &key, &value, MDBX_UPSERT), "write");
            break;
        }
        case metadata:
            m_meta->set_string(k, v, t);
            break;
        case manifest:
            check(m_map->insert(k, v, t));
            break;
        case cached:
            check(m_memory.emplace(k, v).second);
            break;
        case base:
            break;
        }
    }

    void verify(const Tx& t, const std::string& k, const std::string& expected) const {
        switch (m_mode) {
        case service: {
            MDBX_val key = view(k), value{};
            mdbxc::check_mdbx(mdbx_get(t.handle(), m_dbi, &key, &value), "lookup");
            check(value.iov_len == expected.size() &&
                  !std::memcmp(value.iov_base, expected.data(), value.iov_len));
            break;
        }
        case metadata:
            check(m_meta->get_string(k, t) == expected);
            break;
        case manifest:
            check(m_map->at(k, t) == expected);
            break;
        case cached:
            check(m_memory.at(k) == expected);
            break;
        case base:
            break;
        }
    }
};

using Sample = std::map<std::string, double>;
volatile unsigned long long guard = 0;
template <class Op> double cost(int n, Op op) {
    unsigned long long result = 0;
    auto t = Clock::now();
    for (int i = 0; i < n; ++i)
        result += op(i);
    const auto stop = Clock::now();
    guard += result;
    return ns(t, stop) / n;
}

Sample run(const Work& data, Mode mode, int round) {
    Sample s;
    mdbxc::Config cfg;
    cfg.max_dbs = 64;
    cfg.page_size = 4096;
    cfg.pathname = std::string(labels[mode]) + "-" + std::to_string(round) + ".mdbx";
    check(!std::ifstream(cfg.pathname).good());
    {
        auto c = mdbxc::Connection::create(cfg);
        Evidence e(mode, c, true);
        auto w = c->transaction();
        auto a = Clock::now();
        for (unsigned i = 0; i < count; ++i) {
            Rows::create_only(c, data.m_names[i], w, {{0, 42}});
        }
        auto b = Clock::now();
        for (unsigned i = 0; i < count; ++i)
            e.put(w, data.m_names[i], data.m_formats[i]);
        auto d = Clock::now();
        w.commit();
        auto end = Clock::now();
        s["create_seed_per_table"] = ns(a, b) / count;
        s["register_per_table"] = ns(b, d) / count;
        s["writer_32_commit"] = ns(d, end);
    }

    auto a = Clock::now();
    auto c = mdbxc::Connection::create(cfg);
    auto b = Clock::now();
    Evidence e(mode, c, false);
    // In-memory control: repopulated from trusted process constants, not disk.
    if (mode == cached) {
        for (unsigned i = 0; i < count; ++i)
            e.m_memory.emplace(data.m_names[i], data.m_formats[i]);
    }
    auto d = Clock::now();
    s["reopen_env"] = ns(a, b);
    s["setup_side_on_reopen"] = ns(b, d);
    auto r = c->transaction(reader_mode);
    s["bind_check_first_row"] = cost(count, [&c, &r, &e, &data](int i) {
        e.verify(r, data.m_names[i], data.m_formats[i]);
        auto table = Rows::open_existing(c, data.m_names[i], r);
        check(table.at(0, r) == 42);
        return 42;
    });
    const auto& k = data.m_names[0];
    const auto& v = data.m_formats[0];
    auto rows = Rows::open_existing(c, k, r);
    // Compare 32 different descriptor keys on an already-open side DBI.
    s["verify"] = cost(loops, [&e, &r, &data](unsigned i) {
        e.verify(r, data.m_names[i % count], data.m_formats[i % count]);
        return i;
    });
    s["rebind_check_read"] = cost(loops, [&c, &k, &r, &e, &v](int) {
        e.verify(r, k, v);
        auto again = Rows::open_existing(c, k, r);
        return again.at(0, r);
    });
    s["bound_read"] = cost(loops, [&rows, &r](int) { return rows.at(0, r); });
    s["checked_read"] = cost(loops, [&e, &k, &v, &rows, &r](int) {
        e.verify(r, k, v);
        return rows.at(0, r);
    });
    r.commit();
    s["batch_32_reads"] = cost(loops / batch, [&e, &k, &v, &rows, &c](int) {
        auto t = c->transaction(reader_mode);
        e.verify(t, k, v);
        unsigned total = 0;
        for (unsigned i = 0; i < batch; ++i)
            total += rows.at(0, t);
        t.commit();
        check(total == 42 * batch);
        return total;
    });

    auto w = c->transaction();
    s["checked_upsert"] = cost(loops, [&e, &k, &v, &w, &rows](unsigned i) {
        e.verify(w, k, v);
        rows.insert_or_assign(0, i, w);
        return i;
    });
    check(rows.at(0, w) == loops - 1);
    rows.insert_or_assign(0, 0, w);
    s["batch_32_updates"] = cost(loops / batch, [&e, &k, &v, &w, &rows](unsigned i) {
        e.verify(w, k, v);
        for (unsigned j = 0; j < batch; ++j)
            rows.insert_or_assign(0, i * batch + j, w);
        return i;
    });
    check(rows.at(0, w) == loops - 1);
    w.rollback();
    check(rows.at(0) == 42);
    return s;
}
} // namespace

int main() {
    try {
        Work work;
        std::cout << "round,mode,metric,ns_per_unit\n";
        for (int round = 0; round <= repeats; ++round) {
            for (int j = 0; j < modes; ++j) {
                Mode mode = static_cast<Mode>((round + j) % modes);
                const auto metrics = run(work, mode, round);
                if (round == 0) continue;
                for (const auto& metric : metrics) {
                    std::cout << round << ',' << labels[mode] << ',' << metric.first << ',' << metric.second
                              << '\n';
                }
            }
        }
        check(guard != 0);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
