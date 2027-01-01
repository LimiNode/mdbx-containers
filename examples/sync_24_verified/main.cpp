// Trusted single-host MXVO/1 demo. Neither existing listeners nor their
// protocol defaults change. See README.md for the recovery boundary.
#include <mdbx_containers/sync/transports/simple_web/HttpTransport.hpp>
#include "baseline.hpp"
#include <csignal>
#include <fstream>
#include <future>
#include <iostream>
#include <set>
#include <sstream>

namespace sample {
using vo::Node;
using vo::Mutation;
using Type = Mutation::Type;
using vo::Status;
using vo::Message;
using vo::Boundary;
namespace http = mdbxc::sync::simple_web;

const char* route = "/mdbxc/experimental/mxvo/1";
const char* mime = "application/octet-stream";
const std::size_t header_budget = 16384u;

std::uint64_t number(const std::string& value, std::uint64_t maximum) {
    check(!value.empty() && value.find_first_not_of("0123456789") == std::string::npos,
          "expected unsigned decimal integer");
    const auto n = std::stoull(value);
    check(n <= maximum, "integer over range");
    return n;
}

NodeId node(const std::string& value) {
    NodeId result{};
    result.fill(static_cast<std::uint8_t>(number(value, 255)));
    check(!mdbxc::sync::is_zero_sync_id(result), "zero node id");
    return result;
}

struct Options {
    Scope scope;
    NodeId local{}, receiver{};
    std::string path, witness, barrier;
    vo::Limits limits;
    unsigned short port = 0;
    std::uint64_t lose = 0;

    explicit Options(const std::string& config) {
        std::ifstream input(config.c_str());
        check(input.good(), "no configuration file");
        std::set<std::string> seen;
        std::string line;
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            const auto eq = line.find('=');
            check(eq != std::string::npos && line.find('\0') == std::string::npos, "expected key=value");
            const auto key = line.substr(0, eq);
            const auto value = line.substr(eq + 1);
            check(seen.insert(key).second, "duplicate setting");
            if (key == "path") path = value;
            else if (key == "witness") witness = value;
            else if (key == "node") local = node(value);
            else if (key == "receiver") receiver = node(value);
            else if (key == "writer") scope.origin = node(value);
            else if (key == "partition") scope.partition = node(value);
            else if (key == "incarnation") scope.incarnation = node(value);
            else if (key == "db") scope.db = node(value);
            else if (key == "epoch") scope.epoch = number(value, UINT64_MAX);
            else if (key == "port") port = static_cast<unsigned short>(number(value, 65535));
            else if (key == "ttl_ms") limits.ttl = std::chrono::milliseconds(number(value, 3600000));
            else if (key == "message_bytes")
                limits.message_bytes = static_cast<std::uint32_t>(number(value, 16u * 1024u * 1024u));
            else if (key == "fresh_ms") limits.freshness = std::chrono::milliseconds(number(value, 3600000));
            else if (key == "barrier") barrier = value;
            else if (key == "lose") lose = number(value, UINT64_MAX);
            else throw std::runtime_error("unknown setting: " + key);
        }
        check(!input.bad() && !path.empty() && !witness.empty() && path != witness &&
              scope.epoch && seen.count("writer") && seen.count("node") && seen.count("db") &&
              seen.count("incarnation") && seen.count("partition"), "missing endpoint setting");
    }
};

const char* name(Status s) {
    switch (s) {
        case Status::Complete: return "complete";
        case Status::CatchingUp: return "catch-up";
        case Status::Revalidate: return "revalidate";
        case Status::Configuration: return "configuration";
        case Status::Unverified: return "unverified";
        case Status::NewTarget: return "new-target";
        case Status::Fenced: return "fenced";
        case Status::Limit: return "limit";
        case Status::Transport: return "transport";
        case Status::Busy: return "busy";
        case Status::Unsupported: return "unsupported";
        case Status::Reopen: return "reopen";
        case Status::Storage: return "storage";
    }
    return "unknown";
}

const char* label(Boundary b) {
    switch (b) {
        case Boundary::BeforeLocal: return "before-local";
        case Boundary::Local: return "local";
        case Boundary::BeforeApply: return "before-apply";
        case Boundary::Applied: return "applied";
        case Boundary::AckReceived: return "ack";
        case Boundary::Cleaned: return "cleaned";
    }
    return "unknown";
}

std::string bytes_hex(const std::string& text) {
    const char* digits = "0123456789abcdef";
    std::string result;
    for (unsigned char c : text) {
        result.push_back(digits[c >> 4]);
        result.push_back(digits[c & 15u]);
    }
    return result;
}

class Endpoint {
    Options m_settings;
    Witness m_authority;
    std::unique_ptr<Node> m_node;

public:
    Endpoint(const Options& cfg, bool create, const std::vector<Mutation>& genesis = {})
        : m_settings(cfg), m_authority(cfg.witness, cfg.scope) {
        open(create ? Node::Open::Create : Node::Open::Existing, genesis);
    }

    void open(Node::Open mode, const std::vector<Mutation>& genesis = {}) {
        m_node.reset();
        m_node.reset(new Node(m_settings.path, m_settings.scope, m_settings.local, m_authority,
            mode, m_settings.limits, [this](Boundary b) {
                if (m_settings.barrier == label(b)) {
                    std::cout << "BARRIER " << label(b) << std::endl;
                    std::raise(SIGSTOP);
                }
            }, genesis));
    }

    Node& db() const {
        check(static_cast<bool>(m_node), "reopen failed; discard staging and investigate");
        return *m_node;
    }

    Bytes receive(const Bytes& data) {
        const auto answer = db().exchange(data);
        const auto message = Message::decode(answer, m_settings.limits.message_bytes);
        if (message.status == Status::Reopen) {
            open(Node::Open::Existing);
            std::cout << "REOPEN" << std::endl;
        }
        return answer;
    }

    void inspect(std::ostream& out, const NodeId& receiver) const {
        const auto p = db().inspect(receiver);
        out << "STATE through=" << p.through << " ack=" << p.acknowledged
            << " projected=" << p.projected << " ready=" << p.ready << std::endl;
    }

    void inspect() const { inspect(std::cout, m_settings.receiver); }

    void read(std::uint64_t minimum) const {
        const auto view = db().read(minimum);
        for (const auto& pair : view.rows)
            std::cout << "ROW " << bytes_hex(pair.first) << ':' << bytes_hex(pair.second) << '\n';
        for (const auto& pair : view.events)
            std::cout << "EVENT " << bytes_hex(pair.first) << ':' << bytes_hex(pair.second) << '\n';
        std::cout << "READ through=" << view.through << std::endl;
    }
};

// A separate loopback listener. Existing Simple-Web defaults expose only
// pull/push; enabling its legacy logical routes would bypass this profile.
void serve(Endpoint& endpoint, const Options& cfg) {
    using Server = SimpleWeb::Server<SimpleWeb::HTTP>;
    Server server;
    const auto budget = cfg.limits.message_bytes;
    server.config.address = "127.0.0.1";
    server.config.port = cfg.port;
    server.config.thread_pool_size = 1;
    server.config.max_request_streambuf_size = budget + header_budget;
    std::mutex access;
    server.resource[std::string("^") + route + "$"]["POST"] =
        [&endpoint, &access, budget](std::shared_ptr<Server::Response> response,
                                     std::shared_ptr<Server::Request> request) {
            try {
                check(http::detail::header_value(request->header, "Content-Type") == mime, "wrong media");
                const auto data = request->content.string();
                if (data.size() > budget) {
                    response->write(SimpleWeb::status_code("413"), "limit");
                    return;
                }
                Bytes result;
                {
                    std::lock_guard<std::mutex> guard(access);
                    result = endpoint.receive(Bytes(data.begin(), data.end()));
                }
                SimpleWeb::CaseInsensitiveMultimap headers;
                headers.emplace("Content-Type", mime);
                response->write(SimpleWeb::status_code("200"), std::string(result.begin(), result.end()), headers);
            } catch (const std::exception& e) {
                std::cerr << "REJECT " << e.what() << std::endl;
                response->write(SimpleWeb::status_code("400"), "invalid verified exchange");
            }
        };
    server.default_resource["POST"] =
        [](std::shared_ptr<Server::Response> r, std::shared_ptr<Server::Request>) {
            r->write(SimpleWeb::status_code("404"), "unsupported");
        };
    std::promise<unsigned short> started;
    auto port = started.get_future();
    std::thread thread([&server, &started]() {
        try {
            server.start([&started](unsigned short value) { started.set_value(value); });
        } catch (...) {
            try { started.set_exception(std::current_exception()); } catch (...) {}
        }
    });
    try {
        const auto value = port.get();
        std::cout << "PORT " << value << std::endl;
        std::string line;
        while (std::getline(std::cin, line) && line != "stop") {
            std::lock_guard<std::mutex> guard(access);
            try {
                if (line == "inspect") endpoint.inspect();
                else if (line == "read") endpoint.read(0);
                else if (line.substr(0, 5) == "read ") endpoint.read(number(line.substr(5), UINT64_MAX));
                else throw std::runtime_error("expected inspect, read [H] or stop");
            } catch (const std::exception& e) {
                std::cout << "REFUSED " << e.what() << std::endl;
            }
        }
    } catch (...) {
        server.stop();
        thread.join();
        throw;
    }
    server.stop();
    thread.join();
}

struct Client : vo::Peer {
    using Http = SimpleWeb::Client<SimpleWeb::HTTP>;
    unsigned short port;
    std::uint32_t limit;
    std::uint64_t lose;
    std::uint64_t requests = 0;

    Client(unsigned short p, const Options& cfg)
        : port(p), limit(cfg.limits.message_bytes), lose(cfg.lose) {}

    Bytes exchange(const Bytes& request) override {
        ++requests;
        Http client("127.0.0.1:" + std::to_string(port));
        client.config.timeout = 5;
        client.config.timeout_connect = 3;
        client.config.max_response_streambuf_size = limit + header_budget;
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", mime);
        const auto response = client.request("POST", route,
            std::string(request.begin(), request.end()), headers);
        const auto code = std::atoi(response->status_code.c_str());
        if (code != 200) {
            const auto failure = code == 413 ? Status::Limit :
                (code == 404 ? Status::Unsupported :
                 (code == 503 ? Status::Transport : Status::Configuration));
            throw vo::Error(failure, "HTTP " + std::to_string(code));
        }
        vo::require(http::detail::header_value(response->header, "Content-Type") == mime,
                    Status::Unsupported, "expected MXVO content type");
        const auto bytes = response->content.string();
        vo::require(bytes.size() <= limit, Status::Limit, "oversize HTTP response");
        const auto packet = Message::decode(request, limit);
        if (packet.op == Message::Op::Deliver && lose == packet.position) {
            lose = 0;
            throw vo::Error(Status::Transport, "injected answer loss after remote commit");
        }
        return Bytes(bytes.begin(), bytes.end());
    }
};

int dispatch(Endpoint& endpoint, const Options& cfg, unsigned short port, std::size_t limit,
             std::ostream& out = std::cout) {
    Client client(port, cfg);
    // One restart after first publication and one lost response are allowed.
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        const auto result = endpoint.db().dispatch(cfg.receiver, client, limit);
        out << "ROUND status=" << name(result.status) << " through=" << result.through
            << " sent=" << result.sent << " proved=" << result.proved
            << " requests=" << client.requests << " reason=" << result.reason << std::endl;
        endpoint.inspect(out, cfg.receiver);
        if (result.status == Status::Complete) return 0;
        if (result.status == Status::CatchingUp) return 3;
        if (result.status != Status::Reopen && result.status != Status::Transport &&
            result.status != Status::Busy) break;
    }
    return 2;
}

// One live source session for every receiver. Only four peers may be
// in flight; later participants wait in the application's bounded queue.
int fanout(Endpoint& endpoint, const Options& cfg, int argc, char** argv) {
    std::set<NodeId> seen;
    std::vector<std::pair<NodeId, unsigned short>> jobs;
    check(argc > 3 && static_cast<std::size_t>(argc - 3) <= cfg.limits.max_receivers,
          "fanout ID:PORT [ID:PORT ...]");
    for (int i = 3; i < argc; ++i) {
        const std::string route_arg(argv[i]);
        const auto separator = route_arg.find(':');
        check(separator != std::string::npos, "expected ID:PORT");
        const auto receiver = node(route_arg.substr(0, separator));
        const auto port = static_cast<unsigned short>(number(route_arg.substr(separator + 1), 65535));
        check(receiver != cfg.local && seen.insert(receiver).second && port, "invalid target");
        jobs.emplace_back(receiver, port);
    }
    int status = 0;
    using Log = std::pair<int, std::string>;
    for (std::size_t cursor = 0; cursor < jobs.size();) {
        std::vector<std::future<Log>> wave;
        while (cursor < jobs.size() && wave.size() < cfg.limits.max_transfers) {
            const auto job = jobs[cursor++];
            wave.emplace_back(std::async(std::launch::async, [&endpoint, &cfg, job]() {
                auto options = cfg;
                options.receiver = job.first;
                std::ostringstream out;
                out << "TARGET receiver=" << vo::hex_id(job.first) << '\n';
                const int code = dispatch(endpoint, options, job.second, 0, out);
                return Log(code, out.str());
            }));
        }
        for (auto& pending : wave) {
            auto result = pending.get();
            std::cout << result.second << std::flush;
            if (result.first) status = result.first;
        }
    }
    return status;
}

int run(int argc, char** argv) {
    check(argc >= 3, "mxvo NODE.cfg COMMAND [arguments]");
    Options cfg(argv[1]);
    const std::string command = argv[2];
    const bool writer = cfg.local == cfg.scope.origin;
    if (command == "provision" || command == "revoke") {
        check(writer && argc == 3, "requires supervisor command on writer configuration");
        Witness authority(cfg.witness, cfg.scope);
        if (command == "revoke") authority.revoke();
        else authority.provision();
        return 0;
    }
    if (command == "fixture") {
        check(writer && (argc == 4 || (argc == 5 && std::string(argv[4]) == "empty-events")),
              "fixture PATH [empty-events]");
        fixture(argv[3], cfg.scope, argc == 5);
        return 0;
    }
    if (command == "import") {
        check(writer && argc == 4 && argv[3] != cfg.path, "import PATH");
        const auto genesis = snapshot(argv[3], cfg.scope, cfg.limits.message_bytes);
        Endpoint endpoint(cfg, true, genesis);
        endpoint.inspect();
        return 0;
    }
    Endpoint endpoint(cfg, command == "create" || command == "new-server");
    if (command == "serve" || command == "new-server") {
        check(!writer && argc == 3, "listen on a receiver only");
        serve(endpoint, cfg);
        return 0;
    }
    if (command == "fanout") {
        check(writer, "fanout must be initiated by the writer");
        return fanout(endpoint, cfg, argc, argv);
    }
    if (command == "dispatch") {
        check(writer && argc >= 4 && argc <= 5, "dispatch PORT [page-limit]");
        const auto port = static_cast<unsigned short>(number(argv[3], 65535));
        check(port != 0, "missing port");
        const auto limit = argc == 5 ? static_cast<std::size_t>(number(argv[4], 10000000)) : 0u;
        const int result = dispatch(endpoint, cfg, port, limit);
        // Test the loss of the source after a confirmed Finish, outside
        // the endpoint and authority locks.
        if (!result && cfg.barrier == "published") {
            std::cout << "BARRIER published" << std::endl;
            std::raise(SIGSTOP);
        }
        return result;
    }
    if (command == "backup") {
        check(argc == 4 || (argc == 5 && std::string(argv[4]) == "compact"), "backup PATH [compact]");
        mdbxc::BackupOptions options;
        options.mode = argc == 5 ? mdbxc::BackupMode::Compact : mdbxc::BackupMode::Normal;
        endpoint.db().backup(argv[3], options);
    } else if (command == "put" || command == "append") {
        check(argc == 5, "put or append KEY VALUE");
        endpoint.db().commit({{command == "put" ? Type::Put : Type::Append, argv[3], argv[4]}});
    } else if (command == "fill") {
        check(argc == 5, "fill KEY VALUE_BYTES");
        const auto n = static_cast<std::size_t>(number(argv[4], 16u * 1024u * 1024u));
        endpoint.db().commit({{Type::Put, argv[3], std::string(n, 'x')}});
    } else if (command == "remove" && argc == 4) {
        endpoint.db().commit({{Type::Remove, argv[3], ""}});
    } else if (command == "clear" && argc == 3) {
        endpoint.db().commit({{Type::Clear, "", ""}});
    } else if (command == "read") {
        check(argc == 3 || argc == 4, "read [H]");
        endpoint.read(argc == 4 ? number(argv[3], UINT64_MAX) : 0u);
    } else {
        check((command == "create" || command == "inspect") && argc == 3, "unsupported command");
    }
    endpoint.inspect();
    return 0;
}
} // namespace sample

int main(int argc, char** argv) {
    try { return sample::run(argc, argv); }
    catch (const sample::vo::Error& e) {
        std::cerr << "ERROR status=" << sample::name(e.status()) << " reason=" << e.what() << '\n';
    } catch (const std::exception& e) {
        std::cerr << "ERROR " << e.what() << '\n';
    }
    return 2;
}
