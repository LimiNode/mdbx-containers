// Standalone installed-package consumer. Run through CTest on disposable data only.
// "observe" characterizes a violated single-history assumption, not desired behavior.
#include <mdbx_containers.hpp>
#include <mdbx_containers/sync.hpp>

#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace sync = mdbxc::sync;
using Rows = mdbxc::KeyValueTable<std::uint32_t, std::uint32_t>;
using Bytes = std::vector<std::uint8_t>;
const sync::NodeId writer = {{1}}, receiver = {{2}};
const sync::DbId db = {{3}};
const char scope[] = "shared";

void require(bool ok, const std::string& context) {
    if (!ok) throw std::runtime_error(context);
}

std::shared_ptr<mdbxc::Connection> connect(const std::string& path, bool read_only = false) {
    mdbxc::Config config{};
    config.pathname = path;
    config.max_dbs = 64;
    config.read_only = read_only;
    return mdbxc::Connection::create(config);
}

void initialize(const std::string& path, bool is_source, bool is_scoped) {
    auto conn = connect(path);
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(is_source ? writer : receiver, db);
    Rows rows(conn, "rows");
    if (is_source || is_scoped) {
        sync::SelectiveReplicationDescriptor descriptor;
        descriptor.scope_id = scope;
        descriptor.designated_writer_origin = writer;
        descriptor.manifest.push_back(sync::SelectiveReplicationDbi::from(rows));
        engine.register_selective_replication_scope(descriptor);
    }
}

void write_row(const std::string& path, std::uint32_t key, std::uint32_t value) {
    auto conn = connect(path);
    sync::SyncEngine engine(conn);
    require(engine.local_node_id() == writer && engine.db_uuid() == db, path + ": unexpected identity");
    Rows rows(conn, "rows", MDBX_DB_DEFAULTS);
    sync::ThreadLocalChangeAccumulator sink(conn);
    sync::SyncCaptureScope guard(conn, sink);
    rows.insert_or_assign(key, value);
    require(rows.at(key) == value, path + ": capture failed");
}

void verify(const std::string& path, std::uint32_t key7, unsigned tail) {
    auto conn = connect(path, true);
    Rows rows(conn, "rows", MDBX_DB_DEFAULTS);
    require(rows.at(7) == key7 && rows.contains(9) == (tail >= 3) && rows.contains(10) == (tail >= 4)
            && (tail < 3 || rows.at(9) == 33) && (tail < 4 || rows.at(10) == 44), path + ": durable rows");
}

void verify_receiver(const std::string& path, bool is_scoped, std::uint32_t key7, unsigned tail) {
    verify(path, key7, tail);
    auto conn = connect(path, true);
    sync::SyncEngine engine(conn);
    if (is_scoped) {
        require(engine.applied_cursor().last_seq_by_origin.empty(), path + ": changed global cursor");
        require(engine.scoped_applied_sequence(scope) == tail, path + ": scoped cursor");
    } else {
        require(engine.applied_cursor().last_seq_for(writer) == tail, path + ": global cursor");
    }
}

void pull(const std::string& source, const std::string& target, bool is_scoped,
          unsigned expected_batches, unsigned remote_tail, bool expect_scoped_gap = false) {
    auto from = connect(source);
    auto to = connect(target);
    sync::SyncEngine a(from), b(to);
    sync::DirectSyncPeer peer(&a);
    if (is_scoped) {
        sync::SelectiveSyncWorker worker(b, peer, scope);
        const auto result = worker.run_once();
        if (expect_scoped_gap) {
            require(!result.ok && result.error_retryable && result.batches_applied == 0 &&
                    result.error_code == sync::SelectiveReplicationErrorCode::ScopedSequenceGap,
                    target + ": expected retryable gap");
            return;
        }
        require(result.ok && result.batches_applied == expected_batches && result.pages_pulled == 1 &&
                result.remote_tail_known && result.remote_tail == remote_tail &&
                result.receiver_sequence == remote_tail, target + ": scoped pull " + result.error);
    } else {
        sync::SyncWorker worker(b, peer);
        const auto result = worker.run_once();
        require(result.ok && result.batches_applied == expected_batches && result.pages_pulled == 1,
                target + ": global pull " + result.error);
    }
}

// Compare whole single-batch push messages from the two actual captured logs.
Bytes message(const std::string& path, bool is_scoped, unsigned seq) {
    auto conn = connect(path);
    sync::SyncEngine engine(conn);
    if (is_scoped) {
        const auto request = engine.make_scoped_push_request(scope, seq, seq);
        require(request.batches.size() == 1, path + ": missing scoped batch");
        return sync::SelectiveReplicationProtocolCodec::encode_push_request(request);
    }
    const auto request = engine.make_push_request(seq, seq);
    require(request.batches.size() == 1, path + ": missing global batch");
    return sync::TransportMessageCodec::encode_push_request(request);
}

void push(const std::string& source, const std::string& target, bool is_scoped,
          unsigned first, unsigned last, bool expect_rejection = false) {
    auto from = connect(source);
    auto to = connect(target);
    sync::SyncEngine a(from), b(to);
    if (is_scoped) {
        const auto request = a.make_scoped_push_request(scope, first, last);
        require(request.batches.size() == last - first + 1, source + ": incomplete scoped push");
        const auto result = b.handle_scoped_push(request);
        if (expect_rejection) {
            require(!result.ok && !result.error_retryable && result.receiver_sequence == 2 &&
                    result.error_code == sync::SelectiveReplicationErrorCode::ScopedSequenceGap,
                    target + ": expected a conflicting duplicate");
        } else {
            require(result.ok && result.receiver_sequence == last, target + ": scoped push " + result.error);
        }
    } else {
        const auto request = a.make_push_request(first, last);
        require(request.batches.size() == last - first + 1, source + ": incomplete global push");
        const auto result = b.handle_push(request);
        require(result.ok && result.receiver_have.last_seq_for(writer) == last,
                target + ": global push " + result.error);
    }
}

void run(const std::string& prefix, mdbxc::BackupMode mode, bool is_scoped, bool observe) {
    const std::string a = prefix + "-a.mdbx", b = prefix + "-b.mdbx";
    initialize(a, true, is_scoped);
    write_row(a, 7, 11);
    {
        auto source = connect(a);
        mdbxc::BackupOptions options;
        options.mode = mode;
        source->backup_to(b, options);
    }
    verify(b, 11, 1);
    require(message(a, is_scoped, 1) == message(b, is_scoped, 1), prefix + ": different baseline");

    if (!observe) {
        // A is retired at the copy boundary. Only B continues the same history.
        const std::string target = prefix + "-control.mdbx";
        initialize(target, false, is_scoped);
        pull(a, target, is_scoped, 1, 1);
        verify_receiver(target, is_scoped, 11, 1);
        write_row(b, 7, 99);
        pull(b, target, is_scoped, 1, 2);
        push(b, target, is_scoped, 2, 2);
        verify_receiver(target, is_scoped, 99, 2);
        write_row(b, 9, 33);
        pull(b, target, is_scoped, 1, 3);
        pull(b, target, is_scoped, 0, 3);
        verify_receiver(target, is_scoped, 99, 3);
        std::cout << prefix << ": continuous A1->B2->B3, exact retry, 7=99 9=33 cursor=3\n";
        return;
    }

    // One writer at a time, no simultaneous A/B opens. Reusing an old copy
    // after publishing a later commit violates continuous history.
    write_row(a, 7, 22);
    const std::string lag = prefix + "-lag.mdbx", equal = prefix + "-equal.mdbx";
    const std::string jump = prefix + "-jump.mdbx", overlap = prefix + "-overlap.mdbx";
    const std::string duplicate = prefix + "-duplicate.mdbx";
    for (const auto& target : {lag, equal, jump, overlap, duplicate}) {
        initialize(target, false, is_scoped);
        pull(a, target, is_scoped, 2, 2);
        verify_receiver(target, is_scoped, 22, 2);
    }
    pull(b, lag, is_scoped, 0, 1, is_scoped);
    verify_receiver(lag, is_scoped, 22, 2);
    std::cout << prefix << ": A2->B1 " << (is_scoped ? "retryable gap" : "ok, empty") << '\n';

    write_row(b, 7, 99);
    require(message(a, is_scoped, 2) != message(b, is_scoped, 2), prefix + ": expected a fork");
    push(a, duplicate, is_scoped, 2, 2);
    push(b, duplicate, is_scoped, 2, 2, is_scoped);
    verify_receiver(duplicate, is_scoped, 22, 2);
    std::cout << prefix << ": exact retry ok, conflicting B2 "
              << (is_scoped ? "rejected" : "ok, skipped") << "; 7=22 cursor=2\n";
    pull(b, equal, is_scoped, 0, 2);
    verify_receiver(equal, is_scoped, 22, 2);
    std::cout << prefix << ": A2->B2 ok, empty despite different messages\n";

    write_row(b, 9, 33);
    verify(a, 22, 2);
    verify(b, 99, 3);
    for (const auto& target : {lag, equal, jump}) {
        // The jump receiver has never contacted B, not even for a duplicate.
        pull(b, target, is_scoped, 1, 3);
        verify_receiver(target, is_scoped, 22, 3);
        std::cout << target << ": B3 accepted, mixed: 7=22 9=33 cursor=3\n";
    }
    push(b, overlap, is_scoped, 2, 3, is_scoped);
    verify_receiver(overlap, is_scoped, 22, is_scoped ? 2 : 3);
    std::cout << prefix << ": A2->push B[2,3] " << (is_scoped ? "rejected" : "mixed") << '\n';

    // In a separate receiver history, even rechecking the last message is insufficient.
    write_row(a, 9, 33);
    require(message(a, is_scoped, 3) == message(b, is_scoped, 3), prefix + ": expected identical seq=3");
    const std::string suffix = prefix + "-suffix.mdbx";
    initialize(suffix, false, is_scoped);
    pull(a, suffix, is_scoped, 3, 3);
    verify_receiver(suffix, is_scoped, 22, 3);
    write_row(b, 10, 44);
    verify(a, 22, 3);
    verify(b, 99, 4);
    push(b, suffix, is_scoped, 3, 4);
    verify_receiver(suffix, is_scoped, 22, 4);
    std::cout << prefix << ": A3->push B[3,4], identical seq=3; mixed: 7=22 9=33 10=44 cursor=4\n";
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "Run this fixture through CTest");
        const std::string scenario(argv[1]);
        require(scenario == "control" || scenario == "observe", "Unexpected scenario");
        for (bool is_scoped : {false, true}) {
            const std::string prefix = is_scoped ? "scoped-" : "global-";
            run(prefix + "normal", mdbxc::BackupMode::Normal, is_scoped, scenario == "observe");
            run(prefix + "compact", mdbxc::BackupMode::Compact, is_scoped, scenario == "observe");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
