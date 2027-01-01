/**
 * \ingroup mdbxc_examples
 * \brief Multi-process HTTP sync node fleet demo.
 *
 * This example starts several copies of itself through tiny-process-library.
 * Every child process owns its own MDBX environment, HTTP server, sync engine,
 * capture sink, and application loop. The only thing crossing process
 * boundaries is HTTP sync DTO traffic.
 *
 * Default run:
 *
 *   ./sync_18_http_node_fleet
 *
 * It executes two short scenarios:
 *   - master-replica: node A writes, node B only pulls from A;
 *   - mesh: nodes A and B both write and pull from each other.
 *
 * Manual node mode:
 *
 *   ./sync_18_http_node_fleet node A 127.0.0.1 18220 a.mdbx \
 *       16 208 127.0.0.1 18221 32 1 1
 *
 * Type "pause" to stop writing, or "stop" to shut the node down.
 * A fresh node requires an unused path. Manual paths are never deleted.
 * This is a trusted loopback demonstration, not a conflict policy.
 */

#include <mdbx_containers/sync/transports/simple_web/HttpTransport.hpp>
#include <mdbx_containers/tables.hpp>

#include "sync_example_utils.hpp"
#include "example_databases.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <process.hpp>

namespace {

const std::uint8_t kDbSeed = 0xD0;
const std::uint16_t kMasterBasePort = 18220;
const std::uint16_t kMeshBasePort = 18230;

int parse_int(const char* text, const char* label) {
    char* end = nullptr;
    errno = 0;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE ||
        value < (std::numeric_limits<int>::min)() || value > (std::numeric_limits<int>::max)()) {
        throw std::invalid_argument(std::string("invalid ") + label);
    }
    return static_cast<int>(value);
}

std::uint8_t parse_byte_seed(const char* text, const char* label) {
    const int value = parse_int(text, label);
    if (value < 0 || value > 255) {
        throw std::invalid_argument(std::string("invalid ") + label);
    }
    return static_cast<std::uint8_t>(value);
}

std::uint16_t parse_port(const char* text, const char* label) {
    const int value = parse_int(text, label);
    if (value <= 0 || value > 65535) {
        throw std::invalid_argument(std::string("invalid ") + label);
    }
    return static_cast<std::uint16_t>(value);
}

struct NodeOptions {
    std::string name;
    std::string host;
    std::uint16_t port;
    std::string db_path;
    std::uint8_t node_seed;
    std::uint8_t db_seed;
    std::string peer_host;
    std::uint16_t peer_port;
    std::uint8_t peer_node_seed;
    bool active_writer;
    bool fresh_db;
};

using Tick = std::uint32_t;
using Key = std::uint64_t;
using Events = mdbxc::KeyValueTable<Key, std::string>;
using Live = mdbxc::KeyTable<Key>;
using Ticks = mdbxc::KeyValueTable<std::uint32_t, Tick>;

Key event_key(std::uint8_t owner, Tick tick) {
    return (Key(owner) << 32) | tick;
}

void write_activity(const NodeOptions& options,
                    const std::shared_ptr<mdbxc::Connection>& conn,
                    Events& events, Live& live_ids, Ticks& ticks, Tick tick) {
    mdbxc::Transaction txn =
        conn->transaction(mdbxc::TransactionMode::WRITABLE);
    const Key key = event_key(options.node_seed, tick);

    std::ostringstream text;
    text << options.name << " tick " << tick;
    events.insert_or_assign(key, text.str(), txn);
    live_ids.insert(key, txn);

    // Both writers can advance independently, including after a restart.
    ticks.insert_or_assign(options.node_seed, tick, txn);

    if (tick % 4 == 0) {
        const Key old_key = event_key(options.node_seed, tick - 3);
        events.erase(old_key, txn);
        live_ids.erase(old_key, txn);
    }

    txn.commit();
    std::printf("[%s] local write tick=%u\n", options.name.c_str(), static_cast<unsigned>(tick));
}

std::size_t pull_once(const NodeOptions& options,
                      mdbxc::sync::SyncEngine& local_engine,
                      mdbxc::sync::HttpSyncPeer& peer,
                      std::mutex& db_mutex) {
    mdbxc::sync::PullRequest pull;
    pull.requester = sync_example::make_node(options.node_seed);
    pull.db_id = sync_example::make_node(options.db_seed);
    pull.max_batches = 8;
    pull.max_bytes = 1024 * 1024;
    {
        std::lock_guard<std::mutex> lock(db_mutex);
        pull.have = local_engine.applied_cursor();
    }

    const mdbxc::sync::PullResponse response = peer.pull(pull);
    if (!response.ok) {
        throw std::runtime_error("pull failed: " + response.error);
    }
    if (response.batches.empty()) {
        return 0;
    }

    mdbxc::sync::PushRequest push;
    push.sender = sync_example::make_node(options.peer_node_seed);
    push.db_id = pull.db_id;
    push.batches = response.batches;

    mdbxc::sync::PushResponse applied;
    {
        std::lock_guard<std::mutex> lock(db_mutex);
        applied = local_engine.handle_push(push);
    }
    if (!applied.ok) {
        throw std::runtime_error("apply failed: " + applied.error);
    }
    return response.batches.size();
}

// Read-only admission also keeps a mistyped path from creating a new DB.
std::shared_ptr<mdbxc::Connection> reopen(const std::string& path, std::uint8_t owner,
                                          std::uint8_t database) {
    auto cfg = sync_example::config(path);
    cfg.read_only = true;
    auto conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    sync_example::require(engine.local_node_id() == sync_example::make_node(owner) &&
                          engine.db_uuid() == sync_example::make_node(database),
                          "not this node's database");
    Events events(conn, "fleet_events_v2");
    Live live(conn, "fleet_live_v2");
    Ticks ticks(conn, "fleet_ticks_v2");
    return conn;
}

void provision(const NodeOptions& options) {
    // An empty reserved file is not a valid existing environment. Prepare
    // this node's empty schema in private, then copy with no overwrite.
    // There are no application writes, routes or history to clone.
    example::Databases files;
    auto seed = sync_example::open(files.first());
    mdbxc::sync::SyncEngine engine(seed);
    engine.initialize_local_identity(sync_example::make_node(options.node_seed),
                                     sync_example::make_node(options.db_seed));
    Events events(seed, "fleet_events_v2");
    Live live(seed, "fleet_live_v2");
    Ticks ticks(seed, "fleet_ticks_v2");
    seed->backup_to(options.db_path);
}

int run_node(const NodeOptions& options) {
    if (options.fresh_db) provision(options);
    reopen(options.db_path, options.node_seed, options.db_seed);

    auto conn = sync_example::open(options.db_path);
    std::mutex db_mutex;
    mdbxc::sync::SyncEngine engine(conn);

    Events events(conn, "fleet_events_v2");
    Live live_ids(conn, "fleet_live_v2");
    Ticks ticks(conn, "fleet_ticks_v2");
    Tick tick = 0;
    ticks.try_get(options.node_seed, tick, nullptr);

    mdbxc::sync::ThreadLocalChangeAccumulator capture(conn);
    mdbxc::sync::SyncCaptureScope attached(conn, capture);

    mdbxc::sync::HttpSyncServer http_handler(engine);
    mdbxc::sync::simple_web::HttpSyncListenerConfig listener_config;
    listener_config.host = options.host;
    listener_config.port = options.port;
    listener_config.handler_mutex = &db_mutex;
    mdbxc::sync::simple_web::HttpSyncListener http_server(
        http_handler, listener_config);
    http_server.start();
    std::printf("[%s] listening on %s:%u\n",
                options.name.c_str(),
                options.host.c_str(),
                static_cast<unsigned>(http_server.port()));

    mdbxc::sync::simple_web::HttpSyncClientConfig client_config;
    client_config.host = options.peer_host;
    client_config.port = options.peer_port;
    client_config.timeout = std::chrono::seconds(2);
    mdbxc::sync::simple_web::HttpSyncClient http_client(client_config);
    mdbxc::sync::HttpSyncPeer peer(http_client);

    std::atomic<bool> pause_writes(false);
    std::atomic<bool> stop_requested(false);
    std::thread stdin_thread(
        [&pause_writes, &stop_requested, &options]() {
            std::string line;
            while (std::getline(std::cin, line)) {
                if (line == "pause") {
                    pause_writes.store(true, std::memory_order_release);
                    std::printf("[%s] pause command received\n",
                                options.name.c_str());
                    continue;
                }
                if (line == "stop" || line == "quit" || line == "exit") {
                    stop_requested.store(true, std::memory_order_release);
                    std::printf("[%s] stop command received\n",
                                options.name.c_str());
                    return;
                }
            }
            stop_requested.store(true, std::memory_order_release);
        });

    using Clock = std::chrono::steady_clock;
    auto last_contact = Clock::time_point::min();
    bool storage_error = false;
    while (!stop_requested.load(std::memory_order_acquire)) {
        const bool paused = pause_writes.load(std::memory_order_acquire);
        if (options.active_writer && !paused && !storage_error) {
            try {
                std::lock_guard<std::mutex> lock(db_mutex);
                sync_example::require(tick != (std::numeric_limits<Tick>::max)(), "tick limit reached");
                write_activity(options, conn, events, live_ids, ticks, tick + 1);
                ++tick;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[%s] write failed: %s\n", options.name.c_str(), e.what());
                storage_error = true;
            }
        }
        try {
            pull_once(options, engine, peer, db_mutex);
            last_contact = Clock::now();
            if (paused && !storage_error) {
                std::lock_guard<std::mutex> lock(db_mutex);
                const auto applied = engine.applied_cursor().last_seq_for(
                    sync_example::make_node(options.peer_node_seed));
                // Report once writes have stopped, after a successful exchange.
                std::printf("progress %u %llu\n", static_cast<unsigned>(tick),
                            static_cast<unsigned long long>(applied));
                std::fflush(stdout);
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[%s] pull warning: %s\n", options.name.c_str(), e.what());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    stdin_thread.join();
    http_server.stop();
    attached.detach();
    conn->disconnect();
    const bool live = last_contact != Clock::time_point::min() &&
                      Clock::now() - last_contact <= std::chrono::seconds(3);
    std::printf("[%s] stopped local=%u recent_peer=%d\n", options.name.c_str(),
                static_cast<unsigned>(tick), live ? 1 : 0);
    return live && !storage_error ? 0 : 1;
}

NodeOptions parse_node_options(int argc, char** argv) {
    if (argc != 13) {
        throw std::invalid_argument(
            "node mode expects: node <name> <host> <port> <db_path> "
            "<node_seed> <db_seed> <peer_host> <peer_port> "
            "<peer_node_seed> <active_writer> <fresh_db>");
    }

    NodeOptions options;
    options.name = argv[2];
    options.host = argv[3];
    options.port = parse_port(argv[4], "port");
    options.db_path = argv[5];
    options.node_seed = parse_byte_seed(argv[6], "node_seed");
    options.db_seed = parse_byte_seed(argv[7], "db_seed");
    options.peer_host = argv[8];
    options.peer_port = parse_port(argv[9], "peer_port");
    options.peer_node_seed = parse_byte_seed(argv[10], "peer_node_seed");
    const auto writer = parse_int(argv[11], "active_writer");
    const auto fresh = parse_int(argv[12], "fresh_db");
    sync_example::require((writer == 0 || writer == 1) && (fresh == 0 || fresh == 1) &&
                          options.node_seed != options.peer_node_seed && !options.db_path.empty(),
                          "expected distinct node seeds, a database path and 0/1 flags");
    options.active_writer = writer != 0;
    options.fresh_db = fresh != 0;
    return options;
}

std::vector<std::string> node_command(const std::string& executable,
                                      const std::string& name,
                                      std::uint16_t port,
                                      const std::string& db_path,
                                      std::uint8_t node_seed,
                                      std::uint16_t peer_port,
                                      std::uint8_t peer_seed,
                                      bool active_writer, bool fresh = true) {
    std::vector<std::string> args;
    args.push_back(executable);
    args.push_back("node");
    args.push_back(name);
    args.push_back("127.0.0.1");
    args.push_back(std::to_string(static_cast<unsigned>(port)));
    args.push_back(db_path);
    args.push_back(std::to_string(static_cast<unsigned>(node_seed)));
    args.push_back(std::to_string(static_cast<unsigned>(kDbSeed)));
    args.push_back("127.0.0.1");
    args.push_back(std::to_string(static_cast<unsigned>(peer_port)));
    args.push_back(std::to_string(static_cast<unsigned>(peer_seed)));
    args.push_back(active_writer ? "1" : "0");
    args.push_back(fresh ? "1" : "0");
    return args;
}

struct Progress {
    std::uint64_t local = 0;
    std::uint64_t applied = 0;
    bool paused = false;
};

class ChildNode {
public:
    ChildNode(const std::string& name,
              const std::vector<std::string>& command)
        : m_name(name),
          m_process(
              command,
              std::string(),
              [this](const char* bytes, std::size_t n) {
                  print_child_output(bytes, n, false);
              },
              [this](const char* bytes, std::size_t n) {
                  print_child_output(bytes, n, true);
              },
              true) {}

    ~ChildNode() {
        if (!m_reaped) {
            m_process.close_stdin();
            wait();
        }
    }

    void stop() {
        m_process.write("stop\n");
        m_process.close_stdin();
    }

    void pause() {
        m_process.write("pause\n");
    }

    void interrupt() {
        m_process.kill(true);
        sync_example::require(wait() != 0, "replica did not stop abruptly");
    }

    int wait() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        int status = -1;
        while (!m_process.try_get_exit_status(status)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                m_process.kill(true);
                m_process.get_exit_status();
                status = -1;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        m_reaped = true;
        return status;
    }

    Progress progress() const {
        std::lock_guard<std::mutex> lock(output_mutex());
        return m_progress;
    }

private:
    void print_child_output(const char* bytes,
                            std::size_t n,
                            bool is_error) {
        std::lock_guard<std::mutex> lock(output_mutex());
        std::printf("[%s %s] %s", m_name.c_str(), is_error ? "stderr" : "stdout",
                    std::string(bytes, n).c_str());
        if (is_error) return;
        // A pipe callback can contain partial lines or several reports.
        m_lines.append(bytes, n);
        for (auto end = m_lines.find('\n'); end != std::string::npos; end = m_lines.find('\n')) {
            std::istringstream input(m_lines.substr(0, end));
            std::string label;
            Progress next;
            if (input >> label >> next.local >> next.applied && label == "progress") {
                next.paused = true;
                m_progress = next;
            }
            m_lines.erase(0, end + 1);
        }
    }

    static std::mutex& output_mutex() {
        static std::mutex mutex;
        return mutex;
    }

    std::string m_name;
    std::string m_lines;
    Progress m_progress;
    bool m_reaped = false;
    TinyProcessLib::Process m_process;
};

// Derive the expected state from the writer schedule, not from either
// replica. In particular every fourth transaction deletes an older event.
void verify_copy(const std::string& path, std::uint8_t owner, std::uint8_t peer,
                 const Progress& local, const Progress& remote) {
    auto conn = reopen(path, owner, kDbSeed);
    mdbxc::sync::SyncEngine engine(conn);
    Events events(conn, "fleet_events_v2");
    Live live(conn, "fleet_live_v2");
    Ticks ticks(conn, "fleet_ticks_v2");
    const auto rows = events.retrieve_all<std::map>();
    const auto ids = live.retrieve_all<std::set>();
    const auto status = ticks.retrieve_all<std::map>();
    std::size_t count = 0;
    for (const auto seed : {owner, peer}) {
        const auto limit = seed == owner ? local.local : remote.local;
        if (!limit) continue;
        sync_example::require(limit <= (std::numeric_limits<Tick>::max)() &&
                              status.at(seed) == limit, "incorrect writer status");
        for (std::uint64_t i = 1; i <= limit; ++i) {
            if (i % 4 == 1 && i + 3 <= limit) continue;
            const auto key = event_key(seed, static_cast<Tick>(i));
            const std::string prefix = seed == 0x10 ? "A tick " : "B tick ";
            sync_example::require(rows.at(key) == prefix + std::to_string(i) &&
                                  ids.count(key) == 1, "incorrect event or live ID");
            ++count;
        }
    }
    sync_example::require(rows.size() == count && ids.size() == count &&
                          status.size() == (local.local && remote.local ? 2u : 1u),
                          "unexpected records or missing deletes");
    auto read = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    mdbxc::sync::MetaStore meta(conn->env_handle());
    meta.open(read.handle());
    const auto cursor = engine.applied_cursor(read.handle());
    sync_example::require(meta.get_local_seq(read.handle()) == local.local &&
                          cursor.last_seq_for(sync_example::make_node(peer)) == remote.local,
                          "durable positions do not match writer progress");
    std::cout << "[supervisor] verified " << unsigned(owner) << " rows=" << count
              << " local=" << local.local << " peer=" << remote.local << " lag=0\n";
}

int run_supervisor_scenario(const std::string& executable,
                            const std::string& scenario,
                            unsigned seconds) {
    const bool mesh = scenario == "mesh";
    const std::uint16_t base_port =
        mesh ? kMeshBasePort : kMasterBasePort;
    example::Databases files;

    std::printf("[supervisor] starting %s scenario for %u second(s)\n",
                scenario.c_str(),
                seconds);

    ChildNode node_a(
        "A",
        node_command(executable,
                     "A",
                     base_port,
                     files.first(),
                     0x10,
                     static_cast<std::uint16_t>(base_port + 1),
                     0x20,
                     true));
    const auto replica = [&executable, &files, base_port, mesh](bool fresh) {
        return node_command(executable, "B", static_cast<std::uint16_t>(base_port + 1),
                            files.second(), 0x20, base_port, 0x10, mesh, fresh);
    };
    const bool restart = scenario == "restart";
    std::uint64_t checkpoint = 0;
    if (restart) {
        ChildNode first("B", replica(true));
        first.pause(); // pause writes only; continue pulling and reporting
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (first.progress().applied < 4 && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        const auto through = first.progress().applied;
        sync_example::require(through >= 4, "no applied prefix before restart");
        first.interrupt();
        const auto copy = reopen(files.second(), 0x20, kDbSeed);
        checkpoint = mdbxc::sync::SyncEngine(copy).applied_cursor().last_seq_for(
            sync_example::make_node(0x10));
        sync_example::require(checkpoint >= through, "lost applied prefix at restart");
        std::cout << "[supervisor] restarting B at " << checkpoint << std::endl;
    }
    ChildNode node_b("B", replica(!restart));

    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    node_a.pause();
    node_b.pause();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    Progress a, b;
    bool caught_up = false;
    do {
        a = node_a.progress();
        b = node_b.progress();
        if (a.paused && b.paused && a.local >= 4 && b.applied > checkpoint &&
            (mesh ? b.local >= 4 : !b.local) &&
            a.local == b.applied && b.local == a.applied) {
            caught_up = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    } while (std::chrono::steady_clock::now() < deadline);
    node_a.stop();
    node_b.stop();

    const int a_status = node_a.wait();
    const int b_status = node_b.wait();
    std::printf("[supervisor] %s exits: A=%d B=%d\n",
                scenario.c_str(),
                a_status,
                b_status);
    if (!caught_up || a_status != 0 || b_status != 0) {
        std::cerr << "fleet failed: A local/applied=" << a.local << "/" << a.applied
                  << " B local/applied=" << b.local << "/" << b.applied << '\n';
        return 1;
    }
    verify_copy(files.first(), 0x10, 0x20, a, b);
    verify_copy(files.second(), 0x20, 0x10, b, a);
    return 0;
}

void print_usage(const char* executable) {
    std::printf("Usage:\n");
    std::printf("  %s\n", executable);
    std::printf("  %s master-replica [seconds]\n", executable);
    std::printf("  %s mesh [seconds]\n", executable);
    std::printf("  %s restart [seconds]\n", executable);
    std::printf("  %s node <name> <host> <port> <db_path> "
                "<node_seed> <db_seed> <peer_host> <peer_port> "
                "<peer_node_seed> <active_writer> <fresh_db>\n",
                executable);
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc >= 2 && std::string(argv[1]) == "node") {
            return run_node(parse_node_options(argc, argv));
        }

#ifdef SIGPIPE
        std::signal(SIGPIPE, SIG_IGN); // an exited child closes its control pipe
#endif
        const int seconds = argc >= 3 ? parse_int(argv[2], "seconds") : 5;
        sync_example::require(argc <= 3 && seconds >= 1 && seconds <= 3600, "expected 1..3600 seconds");

        if (argc == 1) {
            const int one_way =
                run_supervisor_scenario(argv[0], "master-replica", seconds);
            const int mesh =
                run_supervisor_scenario(argv[0], "mesh", seconds);
            if (one_way == 0 && mesh == 0) {
                std::printf("OK: sync_18_http_node_fleet\n");
                return 0;
            }
            return 1;
        }

        const std::string scenario = argv[1];
        if (scenario == "master-replica" || scenario == "mesh" || scenario == "restart") {
            const int rc = run_supervisor_scenario(
                argv[0], scenario, seconds);
            if (rc == 0) {
                std::printf("OK: sync_18_http_node_fleet (%s)\n",
                            scenario.c_str());
            }
            return rc;
        }

        print_usage(argv[0]);
        return 2;
    } catch (const std::exception& e) {
        std::printf("FAIL: %s\n", e.what());
        print_usage(argv[0]);
        return 1;
    }
}
