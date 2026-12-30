#include <mdbx_containers/sync.hpp>

#include "test_assert.hpp"

#include <cstdio>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

typedef mdbxc::sync::KeyValueLogicalInt32Codec<int> IntKeyCodec;
typedef mdbxc::sync::KeyValueLogicalStringCodec<std::string> StringValueCodec;
typedef mdbxc::sync::KeyValueTableLogicalAdapter<
    int, std::string, IntKeyCodec, StringValueCodec> IntStringAdapter;
typedef mdbxc::sync::KeyValueTableLogicalAdapter<
    long long,
    std::string,
    mdbxc::sync::KeyValueLogicalInt32Codec<long long>,
    StringValueCodec> LongLongInt32StringAdapter;
typedef mdbxc::sync::KeyTableLogicalAdapter<int, IntKeyCodec>
    IntKeyTableAdapter;
typedef mdbxc::sync::KeyMultiValueTableLogicalAdapter<
    int, std::string, IntKeyCodec, StringValueCodec> IntStringMultiAdapter;
typedef mdbxc::sync::KeyOrderedMultiValueTableLogicalAdapter<
    int, std::string, IntKeyCodec, StringValueCodec> IntStringOrderedAdapter;

class ReentrantDestroyCapture : public mdbxc::sync::ILogicalDbiCapture {
public:
    ReentrantDestroyCapture(mdbxc::Connection& connection,
                            const std::string& dbi_name,
                            const mdbxc::sync::LogicalSchemaRef& schema,
                            const mdbxc::sync::DbId& destination,
                            bool& destroyed)
        : m_connection(connection), m_dbi_name(dbi_name), m_schema(schema),
          m_destination(destination), m_destroyed(destroyed) {}

    ~ReentrantDestroyCapture() noexcept override {
        try {
            (void)m_connection.is_connected();
            m_destroyed = true;
        } catch (...) {
        }
    }

    const std::string& dbi_name() const override {
        (void)m_connection.is_connected();
        return m_dbi_name;
    }
    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        (void)m_connection.is_connected();
        return m_schema;
    }
    const mdbxc::sync::DbId& destination() const override {
        (void)m_connection.is_connected();
        return m_destination;
    }

    void record_insert(MDBX_txn*, const void*, const void*) override {}
    void record_erase_key(MDBX_txn*, const void*) override {}
    void record_erase_all_values(MDBX_txn*, const void*,
                                 const void*) override {}
    void record_erase_one_value(MDBX_txn*, const void*,
                                const void*) override {}
    void record_clear(MDBX_txn*) override {}
    void flush_in_txn(MDBX_txn*) override {}
    void discard_txn(MDBX_txn*) noexcept override {}

private:
    mdbxc::Connection& m_connection;
    std::string m_dbi_name;
    mdbxc::sync::LogicalSchemaRef m_schema;
    mdbxc::sync::DbId m_destination;
    bool& m_destroyed;
};

class ReentrantDestroyMultiAdapter : public IntStringMultiAdapter {
public:
    ReentrantDestroyMultiAdapter(table_type& table,
                                 const std::string& schema_id,
                                 mdbxc::Connection& connection,
                                 bool& destroyed)
        : IntStringMultiAdapter(table, schema_id, 3u),
          m_connection(connection), m_destroyed(destroyed) {}

    std::shared_ptr<mdbxc::sync::ILogicalDbiCapture>
    make_automatic_capture(
            const mdbxc::sync::DbId& destination) const {
        return std::shared_ptr<mdbxc::sync::ILogicalDbiCapture>(
            new ReentrantDestroyCapture(
                m_connection, primary_dbi(), schema_ref(), destination,
                m_destroyed));
    }

private:
    mdbxc::Connection& m_connection;
    bool& m_destroyed;
};

struct LateFailStringCodec {
    typedef std::string value_type;

    static std::vector<std::uint8_t> encode(const std::string& value) {
        if (fail_on_value && value == "fail") {
            throw std::runtime_error("forced late logical codec failure");
        }
        return StringValueCodec::encode(value);
    }

    static std::string decode(const std::vector<std::uint8_t>& bytes) {
        return StringValueCodec::decode(bytes);
    }

    static bool fail_on_value;
};

bool LateFailStringCodec::fail_on_value = false;

typedef mdbxc::sync::KeyMultiValueTableLogicalAdapter<
    int, std::string, IntKeyCodec, LateFailStringCodec> LateFailMultiAdapter;

static_assert(mdbxc::sync::detail::KeyValueLogicalIntegerLocalSupported<
                  std::int32_t>::value,
              "int32_t local type must be supported by integer codec");
static_assert(mdbxc::sync::detail::KeyValueLogicalIntegerLocalSupported<
                  long>::value,
              "long can be used only with an explicit integer codec tag");
static_assert(!mdbxc::sync::detail::KeyValueLogicalIntegerLocalSupported<
                  char>::value,
              "plain char must not be supported by integer codec");
static_assert(!mdbxc::sync::detail::KeyValueLogicalIntegerLocalSupported<
                  wchar_t>::value,
              "wchar_t must not be supported by integer codec");
static_assert(!mdbxc::sync::detail::KeyValueLogicalIntegerLocalSupported<
                  char16_t>::value,
              "char16_t must not be supported by integer codec");
static_assert(!mdbxc::sync::detail::KeyValueLogicalIntegerLocalSupported<
                  char32_t>::value,
              "char32_t must not be supported by integer codec");

static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyMultiValueLogicalOpcode::InsertOne) == 1u,
              "KeyMultiValue insert opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyMultiValueLogicalOpcode::EraseKey) == 2u,
              "KeyMultiValue erase-key opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyMultiValueLogicalOpcode::EraseAllValues) == 3u,
              "KeyMultiValue erase-all opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyMultiValueLogicalOpcode::Clear) == 4u,
              "KeyMultiValue clear opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyMultiValueLogicalOpcode::EraseOneValue) == 5u,
              "KeyMultiValue exact-erase opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyOrderedMultiValueLogicalOpcode::AppendOne) == 1u,
              "KeyOrderedMultiValue append opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyOrderedMultiValueDestructiveLogicalOpcode::Append) == 1u,
              "Destructive ordered append opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyOrderedMultiValueDestructiveLogicalOpcode::Erase) == 2u,
              "Destructive ordered erase opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyTableLogicalOpcode::Insert) == 1u,
              "KeyTable insert opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyTableLogicalOpcode::Delete) == 2u,
              "KeyTable delete opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyTableLogicalOpcode::Clear) == 3u,
              "KeyTable clear opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyValueTableLogicalOpcode::Upsert) == 1u,
              "KeyValue upsert opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyValueTableLogicalOpcode::Delete) == 2u,
              "KeyValue delete opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::KeyValueTableLogicalOpcode::Clear) == 3u,
              "KeyValue clear opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::VectorStoreLogicalOpcode::Add) == 1u,
              "VectorStore add opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::VectorStoreLogicalOpcode::Erase) == 2u,
              "VectorStore erase opcode must retain its wire value");
static_assert(mdbxc::sync::opcode_value(
                  mdbxc::sync::VectorStoreLogicalOpcode::Clear) == 3u,
              "VectorStore clear opcode must retain its wire value");

void cleanup(const std::string& p) {
    std::remove(p.c_str());
}

void test_blob_payload_helper_preserves_wire_layout() {
    const std::uint8_t input_raw[] = {0x41u, 0x42u, 0x43u};
    const std::vector<std::uint8_t> input(
        input_raw, input_raw + sizeof(input_raw) / sizeof(input_raw[0]));
    std::vector<std::uint8_t> encoded;
    mdbxc::sync::detail::append_blob_payload(
        encoded, input, "test logical");

    const std::uint8_t expected_raw[] = {
        3u, 0u, 0u, 0u, 0x41u, 0x42u, 0x43u
    };
    const std::vector<std::uint8_t> expected(
        expected_raw,
        expected_raw + sizeof(expected_raw) / sizeof(expected_raw[0]));
    MDBXC_TEST_ASSERT(encoded == expected);

    mdbxc::sync::detail::BlobPayloadCursor cursor(encoded);
    MDBXC_TEST_ASSERT(cursor.read_blob("test logical") == input);
    cursor.ensure_end("test logical");

    bool malformed_payload_threw = false;
    std::vector<std::uint8_t> malformed(encoded.begin(), encoded.end() - 1u);
    try {
        mdbxc::sync::detail::BlobPayloadCursor malformed_cursor(malformed);
        (void)malformed_cursor.read_blob("test logical");
    } catch (const std::runtime_error&) {
        malformed_payload_threw = true;
    }
    MDBXC_TEST_ASSERT(malformed_payload_threw);
}

mdbxc::sync::NodeId make_node(std::uint8_t seed) {
    mdbxc::sync::NodeId n{};
    for (int i = 0; i < 16; ++i) {
        n[i] = static_cast<std::uint8_t>(seed + i);
    }
    return n;
}

enum BadLogicalDeliveryMarkerKeyCase {
    BadLogicalDeliveryMarkerKeySize,
    BadLogicalDeliveryMarkerKeyVersion,
    BadLogicalDeliveryMarkerKeyOrigin,
    BadLogicalDeliveryMarkerKeySequence,
    BadLogicalDeliveryMarkerKeyDigest
};

void copy_first_logical_delivery_marker(
        MDBX_txn* txn,
        mdbxc::sync::LogicalDeliveryStore& store,
        std::vector<std::uint8_t>& key,
        std::vector<std::uint8_t>& value) {
    MDBX_cursor* cursor = nullptr;
    MDBXC_TEST_ASSERT(
        mdbx_cursor_open(txn, store.handle(txn), &cursor) == MDBX_SUCCESS);
    MDBX_val raw_key;
    MDBX_val raw_value;
    const int rc = mdbx_cursor_get(cursor, &raw_key, &raw_value, MDBX_FIRST);
    MDBXC_TEST_ASSERT(rc == MDBX_SUCCESS);
    const std::uint8_t* key_begin =
        static_cast<const std::uint8_t*>(raw_key.iov_base);
    const std::uint8_t* value_begin =
        static_cast<const std::uint8_t*>(raw_value.iov_base);
    key.assign(key_begin, key_begin + raw_key.iov_len);
    value.assign(value_begin, value_begin + raw_value.iov_len);
    mdbx_cursor_close(cursor);
}

void put_raw_logical_delivery_marker(
        MDBX_txn* txn,
        mdbxc::sync::LogicalDeliveryStore& store,
        const std::vector<std::uint8_t>& key,
        const std::vector<std::uint8_t>& value) {
    MDBX_val raw_key = {
        const_cast<std::uint8_t*>(key.empty() ? nullptr : &key[0]),
        key.size()
    };
    MDBX_val raw_value = {
        const_cast<std::uint8_t*>(value.empty() ? nullptr : &value[0]),
        value.size()
    };
    MDBXC_TEST_ASSERT(
        mdbx_put(txn, store.handle(txn), &raw_key, &raw_value,
                 MDBX_NOOVERWRITE) == MDBX_SUCCESS);
}

mdbxc::sync::LogicalSchemaRecord make_record(const std::string& dbi_name,
                                             std::uint32_t version = 1) {
    mdbxc::sync::LogicalSchemaRecord record;
    record.dbi_name = dbi_name;
    record.kind = mdbxc::sync::LogicalTableKind::KeyValue;
    record.schema_version = version;
    record.dbi_names.push_back(dbi_name);
    return record;
}

mdbxc::sync::LogicalSchemaRecord make_key_table_record(
        const std::string& dbi_name,
        std::uint32_t version = 1) {
    mdbxc::sync::LogicalSchemaRecord record;
    record.dbi_name = dbi_name;
    record.kind = mdbxc::sync::LogicalTableKind::KeyTable;
    record.schema_version = version;
    record.dbi_names.push_back(dbi_name);
    return record;
}

mdbxc::sync::LogicalSchemaRecord make_key_multi_value_record(
        const std::string& dbi_name,
        std::uint32_t version = 1) {
    mdbxc::sync::LogicalSchemaRecord record;
    record.dbi_name = dbi_name;
    record.kind = mdbxc::sync::LogicalTableKind::KeyMultiValue;
    record.schema_version = version;
    record.dbi_names.push_back(dbi_name);
    return record;
}

mdbxc::sync::LogicalSchemaRecord make_key_ordered_multi_value_record(
        const std::string& dbi_name,
        std::uint32_t version = 1) {
    mdbxc::sync::LogicalSchemaRecord record;
    record.dbi_name = dbi_name;
    record.kind = mdbxc::sync::LogicalTableKind::KeyOrderedMultiValue;
    record.schema_version = version;
    record.dbi_names.push_back(dbi_name);
    return record;
}

mdbxc::sync::LogicalChangeFrame make_outbox_test_frame(
        const std::string& schema_id,
        std::uint8_t payload_byte) {
    mdbxc::sync::LogicalSchemaRef ref;
    ref.schema_id = schema_id;
    ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
    ref.schema_version = 1u;
    std::vector<std::uint8_t> payload(1u, payload_byte);
    mdbxc::sync::LogicalChangeFrame frame;
    frame.changes.push_back(mdbxc::sync::LogicalChange(
        ref, 1u, 0u, payload));
    return frame;
}

class CountingApplyObserver : public mdbxc::sync::ISyncApplyObserver {
public:
    CountingApplyObserver()
        : calls(0), generation(0), applied_batches(0), applied_ops(0) {}

    void on_sync_apply_committed(
        const mdbxc::sync::SyncApplyEvent& event) override {
        ++calls;
        generation = event.generation;
        applied_batches = event.applied_batches;
        applied_ops = event.applied_ops;
        affected_dbi_names = event.affected_dbi_names;
    }

    std::size_t calls;
    std::uint64_t generation;
    std::size_t applied_batches;
    std::size_t applied_ops;
    std::vector<std::string> affected_dbi_names;
};

class ThrowingLogicalDeliveryOutbox
        : public mdbxc::sync::ILogicalDeliveryOutbox {
public:
    mdbxc::sync::LogicalDeliveryEnvelope enqueue_logical_delivery(
            MDBX_txn*,
            const mdbxc::sync::DbId&,
            const mdbxc::sync::NodeId&,
            const mdbxc::sync::LogicalChangeFrame&,
            const mdbxc::sync::CodecBounds*) override {
        throw std::runtime_error("logical delivery outbox failure");
    }
};

class InvalidLogicalDeliveryPeer : public mdbxc::sync::ILogicalDeliveryPeer {
public:
    enum Mode {
        FailedCurrentDelivery,
        SuccessfulRetryableDelivery,
        WrongDestination,
        WrongReceiver,
        WrongOrigin,
        AckBeyondDelivery
    };

    InvalidLogicalDeliveryPeer(const mdbxc::sync::NodeId& node,
                               const mdbxc::sync::DbId& db_uuid,
                               Mode mode)
        : m_mode(mode) {
        m_hello.node_id = node;
        m_hello.db_uuid = db_uuid;
        m_hello.capabilities.flags = static_cast<std::uint64_t>(
            mdbxc::sync::LogicalDeliveryCapability::OrderedDelivery);
    }

    mdbxc::sync::LogicalDeliveryHello logical_delivery_hello() override {
        return m_hello;
    }

    mdbxc::sync::LogicalDeliveryAcknowledgement
    deliver_ordered_logical_delivery(
            const mdbxc::sync::LogicalDeliveryEnvelope& envelope,
            const mdbxc::sync::CodecBounds*) override {
        return make_acknowledgement(envelope, m_hello.node_id);
    }

    mdbxc::sync::LogicalDeliveryAcknowledgement
    deliver_ordered_logical_request(
            const mdbxc::sync::LogicalDeliveryRequest& request,
            const mdbxc::sync::CodecBounds*) override {
        return make_acknowledgement(request.envelope, request.receiver_node_id);
    }

private:
    mdbxc::sync::LogicalDeliveryAcknowledgement make_acknowledgement(
            const mdbxc::sync::LogicalDeliveryEnvelope& envelope,
            const mdbxc::sync::NodeId& receiver) const {
        mdbxc::sync::LogicalDeliveryAcknowledgement acknowledgement;
        acknowledgement.destination_db_uuid = envelope.destination_db_uuid;
        acknowledgement.receiver_node_id = receiver;
        acknowledgement.origin_node_id = envelope.origin_node_id;
        acknowledgement.acknowledged_through = envelope.origin_sequence;
        switch (m_mode) {
        case FailedCurrentDelivery:
            acknowledgement.ok = false;
            acknowledgement.retryable = true;
            acknowledgement.error = "retry";
            break;
        case SuccessfulRetryableDelivery:
            acknowledgement.retryable = true;
            break;
        case WrongDestination:
            acknowledgement.destination_db_uuid = make_node(0xEE);
            break;
        case WrongReceiver:
            acknowledgement.receiver_node_id = make_node(0xED);
            break;
        case WrongOrigin:
            acknowledgement.origin_node_id = make_node(0xEF);
            break;
        case AckBeyondDelivery:
            ++acknowledgement.acknowledged_through;
            break;
        }
        return acknowledgement;
    }

    mdbxc::sync::LogicalDeliveryHello m_hello;
    Mode m_mode;
};

class RawWritingLogicalAdapter : public mdbxc::sync::ILogicalTableAdapter {
public:
    RawWritingLogicalAdapter(
            mdbxc::KeyValueTable<int, std::string>& table,
            const std::string& schema_id)
        : m_table(table),
          m_schema_id(schema_id) {}

    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        mdbxc::sync::LogicalSchemaRef ref;
        ref.schema_id = m_schema_id;
        ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
        ref.schema_version = 1;
        return ref;
    }

    std::string primary_dbi() const override {
        return m_table.dbi_name();
    }

    std::vector<std::string> affected_dbis() const override {
        std::vector<std::string> out;
        out.push_back(m_table.dbi_name());
        return out;
    }

    mdbxc::sync::LogicalApplyResult preflight(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) const override {
        (void)txn;
        if (change.schema.schema_id != m_schema_id) {
            return mdbxc::sync::LogicalApplyResult::failure(
                "unexpected schema id");
        }
        return mdbxc::sync::LogicalApplyResult::success();
    }

    mdbxc::sync::LogicalApplyResult apply(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) override {
        (void)change;
        m_table.insert_or_assign(30, "thirty", txn);
        return mdbxc::sync::LogicalApplyResult::success();
    }

private:
    mdbxc::KeyValueTable<int, std::string>& m_table;
    std::string m_schema_id;
};

class OrderedDeliveryRequiredAdapter
        : public mdbxc::sync::ILogicalTableAdapter {
public:
    OrderedDeliveryRequiredAdapter(const std::string& dbi_name,
                                   const std::string& schema_id)
        : m_dbi_name(dbi_name),
          m_schema_id(schema_id),
          apply_calls(0u) {}

    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        return mdbxc::sync::LogicalSchemaRef(
            m_schema_id,
            mdbxc::sync::LogicalTableKind::KeyOrderedMultiValue,
            1u);
    }

    std::string primary_dbi() const override {
        return m_dbi_name;
    }

    std::vector<std::string> affected_dbis() const override {
        std::vector<std::string> out;
        out.push_back(m_dbi_name);
        return out;
    }

    bool requires_ordered_delivery() const override {
        return true;
    }

    mdbxc::sync::LogicalApplyResult preflight(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) const override {
        (void)txn;
        (void)change;
        return mdbxc::sync::LogicalApplyResult::success();
    }

    mdbxc::sync::LogicalApplyResult apply(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) override {
        (void)txn;
        (void)change;
        ++apply_calls;
        return mdbxc::sync::LogicalApplyResult::success();
    }

    std::size_t apply_calls;

private:
    std::string m_dbi_name;
    std::string m_schema_id;
};

class MultiDbiLogicalAdapter : public mdbxc::sync::ILogicalTableAdapter {
public:
    MultiDbiLogicalAdapter(
            mdbxc::KeyValueTable<int, std::string>& table,
            const std::string& secondary_dbi_name,
            const std::string& schema_id)
        : m_table(table),
          m_secondary_dbi_name(secondary_dbi_name),
          m_schema_id(schema_id) {}

    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        mdbxc::sync::LogicalSchemaRef ref;
        ref.schema_id = m_schema_id;
        ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
        ref.schema_version = 1;
        return ref;
    }

    std::string primary_dbi() const override {
        return m_table.dbi_name();
    }

    std::vector<std::string> affected_dbis() const override {
        std::vector<std::string> out;
        out.push_back(m_table.dbi_name());
        out.push_back(m_secondary_dbi_name);
        return out;
    }

    mdbxc::sync::LogicalApplyResult preflight(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) const override {
        (void)txn;
        (void)change;
        return mdbxc::sync::LogicalApplyResult::success();
    }

    mdbxc::sync::LogicalApplyResult apply(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) override {
        (void)change;
        m_table.insert_or_assign(31, "thirty-one", txn);
        return mdbxc::sync::LogicalApplyResult::success();
    }

private:
    mdbxc::KeyValueTable<int, std::string>& m_table;
    std::string m_secondary_dbi_name;
    std::string m_schema_id;
};

class LegacySingleDbiLogicalAdapter
        : public mdbxc::sync::ILogicalTableAdapter {
public:
    LegacySingleDbiLogicalAdapter(
            mdbxc::KeyValueTable<int, std::string>& table,
            const std::string& schema_id)
        : m_table(table),
          m_schema_id(schema_id) {}

    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        mdbxc::sync::LogicalSchemaRef ref;
        ref.schema_id = m_schema_id;
        ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
        ref.schema_version = 1;
        return ref;
    }

    std::vector<std::string> affected_dbis() const override {
        std::vector<std::string> out;
        out.push_back(m_table.dbi_name());
        return out;
    }

    mdbxc::sync::LogicalApplyResult preflight(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) const override {
        (void)txn;
        (void)change;
        return mdbxc::sync::LogicalApplyResult::success();
    }

    mdbxc::sync::LogicalApplyResult apply(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) override {
        (void)change;
        m_table.insert_or_assign(32, "thirty-two", txn);
        return mdbxc::sync::LogicalApplyResult::success();
    }

private:
    mdbxc::KeyValueTable<int, std::string>& m_table;
    std::string m_schema_id;
};

class LegacyMultiDbiLogicalAdapter : public LegacySingleDbiLogicalAdapter {
public:
    LegacyMultiDbiLogicalAdapter(
            mdbxc::KeyValueTable<int, std::string>& table,
            const std::string& secondary_dbi_name,
            const std::string& schema_id)
        : LegacySingleDbiLogicalAdapter(table, schema_id),
          m_secondary_dbi_name(secondary_dbi_name),
          m_table(table) {}

    std::vector<std::string> affected_dbis() const override {
        std::vector<std::string> out;
        out.push_back(m_table.dbi_name());
        out.push_back(m_secondary_dbi_name);
        return out;
    }

private:
    std::string m_secondary_dbi_name;
    mdbxc::KeyValueTable<int, std::string>& m_table;
};

class ConfigurablePrimaryLogicalAdapter
        : public mdbxc::sync::ILogicalTableAdapter {
public:
    ConfigurablePrimaryLogicalAdapter(
            mdbxc::KeyValueTable<int, std::string>& table,
            const std::string& schema_id,
            const std::string& primary_dbi,
            const std::vector<std::string>& affected_dbis)
        : m_table(table),
          m_schema_id(schema_id),
          m_primary_dbi(primary_dbi),
          m_affected_dbis(affected_dbis) {}

    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        mdbxc::sync::LogicalSchemaRef ref;
        ref.schema_id = m_schema_id;
        ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
        ref.schema_version = 1;
        return ref;
    }

    std::vector<std::string> affected_dbis() const override {
        return m_affected_dbis;
    }

    std::string primary_dbi() const override {
        return m_primary_dbi;
    }

    mdbxc::sync::LogicalApplyResult preflight(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) const override {
        (void)txn;
        (void)change;
        return mdbxc::sync::LogicalApplyResult::success();
    }

    mdbxc::sync::LogicalApplyResult apply(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) override {
        (void)change;
        m_table.insert_or_assign(33, "thirty-three", txn);
        return mdbxc::sync::LogicalApplyResult::success();
    }

private:
    mdbxc::KeyValueTable<int, std::string>& m_table;
    std::string m_schema_id;
    std::string m_primary_dbi;
    std::vector<std::string> m_affected_dbis;
};

class ThrowingPreflightLogicalAdapter
        : public mdbxc::sync::ILogicalTableAdapter {
public:
    ThrowingPreflightLogicalAdapter(
            mdbxc::KeyValueTable<int, std::string>& table,
            const std::string& schema_id)
        : m_table(table),
          m_schema_id(schema_id) {}

    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        mdbxc::sync::LogicalSchemaRef ref;
        ref.schema_id = m_schema_id;
        ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
        ref.schema_version = 1;
        return ref;
    }

    std::string primary_dbi() const override {
        return m_table.dbi_name();
    }

    std::vector<std::string> affected_dbis() const override {
        std::vector<std::string> out;
        out.push_back(m_table.dbi_name());
        return out;
    }

    mdbxc::sync::LogicalApplyResult preflight(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) const override {
        (void)txn;
        (void)change;
        throw std::runtime_error("forced logical preflight failure");
    }

    mdbxc::sync::LogicalApplyResult apply(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) override {
        (void)change;
        m_table.insert_or_assign(88, "should-not-apply", txn);
        return mdbxc::sync::LogicalApplyResult::success();
    }

private:
    mdbxc::KeyValueTable<int, std::string>& m_table;
    std::string m_schema_id;
};

class CountingDeliveryLogicalAdapter
        : public mdbxc::sync::ILogicalTableAdapter {
public:
    CountingDeliveryLogicalAdapter(
            mdbxc::KeyValueTable<int, std::string>& table,
            const std::string& schema_id,
            int& calls,
            bool* preflight_should_fail = nullptr,
            bool* affected_should_fail = nullptr,
            int* affected_calls = nullptr)
        : m_table(table),
          m_schema_id(schema_id),
          m_calls(calls),
          m_preflight_should_fail(preflight_should_fail),
          m_affected_should_fail(affected_should_fail),
          m_affected_calls(affected_calls) {}

    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        mdbxc::sync::LogicalSchemaRef ref;
        ref.schema_id = m_schema_id;
        ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
        ref.schema_version = 1;
        return ref;
    }

    std::string primary_dbi() const override {
        return m_table.dbi_name();
    }

    std::vector<std::string> affected_dbis() const override {
        if (m_affected_calls != nullptr) {
            ++(*m_affected_calls);
        }
        if (m_affected_should_fail != nullptr &&
                *m_affected_should_fail) {
            throw std::runtime_error("forced logical delivery affected_dbis failure");
        }
        std::vector<std::string> out;
        out.push_back(m_table.dbi_name());
        return out;
    }

    mdbxc::sync::LogicalApplyResult preflight(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) const override {
        (void)txn;
        (void)change;
        if (m_preflight_should_fail != nullptr &&
                *m_preflight_should_fail) {
            return mdbxc::sync::LogicalApplyResult::failure(
                "forced logical delivery preflight failure");
        }
        return mdbxc::sync::LogicalApplyResult::success();
    }

    mdbxc::sync::LogicalApplyResult apply(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) override {
        (void)change;
        ++m_calls;
        m_table.insert_or_assign(90, std::to_string(m_calls), txn);
        return mdbxc::sync::LogicalApplyResult::success();
    }

private:
    mdbxc::KeyValueTable<int, std::string>& m_table;
    std::string m_schema_id;
    int& m_calls;
    bool* m_preflight_should_fail;
    bool* m_affected_should_fail;
    int* m_affected_calls;
};

class CountingOnlyDeliveryLogicalAdapter
        : public mdbxc::sync::ILogicalTableAdapter {
public:
    CountingOnlyDeliveryLogicalAdapter(const std::string& dbi_name,
                                       const std::string& schema_id,
                                       int& calls)
        : m_dbi_name(dbi_name),
          m_schema_id(schema_id),
          m_calls(calls) {}

    mdbxc::sync::LogicalSchemaRef schema_ref() const override {
        mdbxc::sync::LogicalSchemaRef ref;
        ref.schema_id = m_schema_id;
        ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
        ref.schema_version = 1;
        return ref;
    }

    std::string primary_dbi() const override {
        return m_dbi_name;
    }

    std::vector<std::string> affected_dbis() const override {
        std::vector<std::string> out;
        out.push_back(m_dbi_name);
        return out;
    }

    mdbxc::sync::LogicalApplyResult preflight(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) const override {
        (void)txn;
        (void)change;
        return mdbxc::sync::LogicalApplyResult::success();
    }

    mdbxc::sync::LogicalApplyResult apply(
            MDBX_txn* txn,
            const mdbxc::sync::LogicalChange& change) override {
        (void)txn;
        (void)change;
        ++m_calls;
        return mdbxc::sync::LogicalApplyResult::success();
    }

private:
    std::string m_dbi_name;
    std::string m_schema_id;
    int& m_calls;
};

class ThrowingFlushSink : public mdbxc::sync::ISyncCaptureSink {
public:
    void record_change(MDBX_txn* txn,
                       const std::string& dbi_name,
                       mdbxc::sync::ChangeOpType op_type,
                       std::uint32_t dbi_flags,
                       const std::vector<std::uint8_t>& storage_key,
                       const std::vector<std::uint8_t>& value) override {
        (void)txn;
        (void)dbi_name;
        (void)op_type;
        (void)dbi_flags;
        (void)storage_key;
        (void)value;
    }

    void flush_in_txn(MDBX_txn* txn) override {
        (void)txn;
        throw std::runtime_error("forced logical capture commit failure");
    }
};

void test_key_value_logical_adapter_applies_basic_ops() {
    const std::string path = "test_key_value_logical_adapter_basic.mdbx";
    const std::string dbi_name = "logical_key_value_items";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x10), make_node(0xA0));
    engine.register_logical_schema("app.logical_kv.v1",
                                   make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv.v1");
    MDBXC_TEST_ASSERT(adapter.primary_dbi() == dbi_name);
    MDBXC_TEST_ASSERT(adapter.affected_dbis().size() == 1u);
    MDBXC_TEST_ASSERT(adapter.affected_dbis()[0] == dbi_name);
    mdbxc::sync::LogicalTableRegistry registry;
    registry.register_adapter(&adapter);

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_upsert(1, "one"));
    changes.push_back(adapter.make_upsert(2, "two"));
    changes.push_back(adapter.make_upsert(3, ""));
    changes.push_back(adapter.make_delete(1));

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        const mdbxc::sync::LogicalApplyResult result =
            registry.preflight_then_apply(txn.handle(), changes);
        MDBXC_TEST_ASSERT(result.ok);
        txn.commit();
    }

    MDBXC_TEST_ASSERT(!table.contains(1));
    const std::pair<bool, std::string> found = table.find_compat(2);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "two");
    const std::pair<bool, std::string> empty_found = table.find_compat(3);
    MDBXC_TEST_ASSERT(empty_found.first);
    MDBXC_TEST_ASSERT(empty_found.second.empty());
    MDBXC_TEST_ASSERT(table.count() == 2u);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        std::vector<mdbxc::sync::LogicalChange> clear_changes;
        clear_changes.push_back(adapter.make_clear());
        const mdbxc::sync::LogicalApplyResult result =
            registry.preflight_then_apply(txn.handle(), clear_changes);
        MDBXC_TEST_ASSERT(result.ok);
        txn.commit();
    }
    MDBXC_TEST_ASSERT(table.count() == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_adapter_applies_through_sync_engine() {
    const std::string path = "test_key_value_logical_adapter_engine.mdbx";
    const std::string dbi_name = "logical_key_value_engine";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x16), make_node(0xA6));
    engine.register_logical_schema("app.logical_kv_engine.v1",
                                   make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_engine.v1");
    engine.register_logical_adapter(adapter);
    MDBXC_TEST_ASSERT(engine.logical_adapter_count() == 1u);

    CountingApplyObserver observer;
    const std::uint64_t token =
        conn->add_sync_apply_observer(&observer);

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_upsert(11, "eleven"));
    changes.push_back(adapter.make_upsert(12, "twelve"));
    changes.push_back(adapter.make_delete(12));

    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);

    const std::pair<bool, std::string> found = table.find_compat(11);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "eleven");
    MDBXC_TEST_ASSERT(!table.contains(12));
    MDBXC_TEST_ASSERT(observer.calls == 1u);
    MDBXC_TEST_ASSERT(observer.generation == conn->sync_apply_generation());
    MDBXC_TEST_ASSERT(observer.applied_batches == 1u);
    MDBXC_TEST_ASSERT(observer.applied_ops == changes.size());
    MDBXC_TEST_ASSERT(observer.affected_dbi_names.size() == 1u);
    MDBXC_TEST_ASSERT(observer.affected_dbi_names[0] == dbi_name);

    MDBXC_TEST_ASSERT(conn->remove_sync_apply_observer(token));
    MDBXC_TEST_ASSERT(engine.unregister_logical_adapter(
        "app.logical_kv_engine.v1"));
    MDBXC_TEST_ASSERT(engine.logical_adapter_count() == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_table_logical_adapter_applies_through_sync_engine() {
    const std::string path = "test_key_table_logical_adapter_engine.mdbx";
    const std::string dbi_name = "logical_key_table_engine";
    const std::string schema_id = "app.logical_key_table_engine.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x48), make_node(0xD1));
    engine.register_logical_schema(
        schema_id, make_key_table_record(dbi_name));

    mdbxc::KeyTable<int> table(conn, dbi_name);
    IntKeyTableAdapter adapter(table, schema_id);
    engine.register_logical_adapter(adapter);

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_insert(11));
    changes.push_back(adapter.make_insert(12));
    changes.push_back(adapter.make_delete(11));

    mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(!table.contains(11));
    MDBXC_TEST_ASSERT(table.contains(12));
    MDBXC_TEST_ASSERT(table.count() == 1u);

    changes.clear();
    changes.push_back(adapter.make_clear());
    result = engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(table.count() == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_table_logical_adapter_rejects_malformed_payload() {
    const std::string path = "test_key_table_logical_adapter_malformed.mdbx";
    const std::string dbi_name = "logical_key_table_malformed";
    const std::string schema_id = "app.logical_key_table_malformed.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x49), make_node(0xD2));
    engine.register_logical_schema(
        schema_id, make_key_table_record(dbi_name));

    mdbxc::KeyTable<int> table(conn, dbi_name);
    IntKeyTableAdapter adapter(table, schema_id);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalChange malformed = adapter.make_insert(5);
    malformed.payload.push_back(0xffu);
    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(malformed);

    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("payload") != std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(5));

    conn->disconnect();
    cleanup(path);
}

void test_logical_adapter_can_require_ordered_delivery() {
    const std::string path =
        "test_logical_adapter_requires_ordered_delivery.mdbx";
    const std::string dbi_name = "logical_ordered_delivery_required";
    const std::string schema_id = "app.logical_ordered_delivery_required.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId local_node = make_node(0x6Au);
    const mdbxc::sync::NodeId remote_node = make_node(0x6Bu);
    const mdbxc::sync::DbId db_uuid = make_node(0xDAu);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, db_uuid);
    const mdbxc::sync::LogicalSchemaRecord unbound_record =
        make_key_ordered_multi_value_record(dbi_name);
    mdbxc::sync::LogicalSchemaRecord record = unbound_record;
    record.ordered_delivery_origin_node_id = remote_node;
    engine.register_logical_schema(schema_id, unbound_record);

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    OrderedDeliveryRequiredAdapter adapter(dbi_name, schema_id);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalChange change;
    change.schema = adapter.schema_ref();
    change.opcode = 1u;
    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(change);

    const mdbxc::sync::LogicalApplyResult direct =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!direct.ok);
    MDBXC_TEST_ASSERT(direct.error.find("ordered delivery") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 0u);

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = remote_node;
    envelope.origin_sequence = 1u;
    envelope.frame_id = "ordered-required";
    envelope.frame.changes = changes;

    const mdbxc::sync::LogicalApplyResult unordered =
        engine.apply_logical_delivery_envelope(envelope);
    MDBXC_TEST_ASSERT(!unordered.ok);
    MDBXC_TEST_ASSERT(unordered.error.find("ordered delivery") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 0u);

    const mdbxc::sync::LogicalDeliveryAcknowledgement ordered =
        engine.apply_ordered_logical_delivery_envelope(envelope);
    MDBXC_TEST_ASSERT(!ordered.ok);
    MDBXC_TEST_ASSERT(!ordered.retryable);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 0u);

    engine.migrate_logical_schema(schema_id, unbound_record, record);
    const mdbxc::sync::LogicalDeliveryAcknowledgement migrated_ordered =
        engine.apply_ordered_logical_delivery_envelope(envelope);
    MDBXC_TEST_ASSERT(migrated_ordered.ok);
    MDBXC_TEST_ASSERT(migrated_ordered.acknowledged_through == 1u);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 1u);

    mdbxc::sync::LogicalDeliveryEnvelope conflicting = envelope;
    conflicting.frame_id = "ordered-required-conflict";
    const mdbxc::sync::LogicalDeliveryAcknowledgement conflict =
        engine.apply_ordered_logical_delivery_envelope(conflicting);
    MDBXC_TEST_ASSERT(!conflict.ok);
    MDBXC_TEST_ASSERT(!conflict.retryable);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 1u);

    mdbxc::sync::LogicalDeliveryEnvelope wrong_origin = envelope;
    wrong_origin.origin_node_id = make_node(0x6Cu);
    const mdbxc::sync::LogicalDeliveryAcknowledgement wrong_origin_ack =
        engine.apply_ordered_logical_delivery_envelope(wrong_origin);
    MDBXC_TEST_ASSERT(!wrong_origin_ack.ok);
    MDBXC_TEST_ASSERT(!wrong_origin_ack.retryable);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 1u);

    conn->disconnect();
    cleanup(path);
}

void test_ordered_logical_delivery_origin_binding_survives_reopen() {
    const std::string path =
        "test_ordered_logical_delivery_origin_binding.mdbx";
    const std::string dbi_name = "logical_ordered_delivery_binding";
    const std::string schema_id = "app.logical_ordered_delivery_binding.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;

    const mdbxc::sync::NodeId local_node = make_node(0x6Du);
    const mdbxc::sync::NodeId origin_a = make_node(0x6Eu);
    const mdbxc::sync::NodeId origin_b = make_node(0x6Fu);
    const mdbxc::sync::DbId db_uuid = make_node(0xDBu);
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = origin_a;

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = origin_a;
    envelope.origin_sequence = 1u;
    envelope.frame_id = "ordered-binding-a";
    mdbxc::sync::LogicalSchemaRef ref(
        schema_id,
        mdbxc::sync::LogicalTableKind::KeyOrderedMultiValue,
        1u);
    envelope.frame.changes.push_back(
        mdbxc::sync::LogicalChange(ref, 1u, 0u,
                                   std::vector<std::uint8_t>()));

    {
        std::shared_ptr<mdbxc::Connection> conn =
            mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, db_uuid);
        engine.register_logical_schema(schema_id, record);
        mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
        OrderedDeliveryRequiredAdapter adapter(dbi_name, schema_id);
        engine.register_logical_adapter(adapter);

        const mdbxc::sync::LogicalDeliveryAcknowledgement applied =
            engine.apply_ordered_logical_delivery_envelope(envelope);
        MDBXC_TEST_ASSERT(applied.ok);
        MDBXC_TEST_ASSERT(adapter.apply_calls == 1u);
        conn->disconnect();
    }

    {
        std::shared_ptr<mdbxc::Connection> conn =
            mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, db_uuid);
        engine.register_logical_schema(schema_id, record);
        mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
        OrderedDeliveryRequiredAdapter adapter(dbi_name, schema_id);
        engine.register_logical_adapter(adapter);

        mdbxc::sync::LogicalDeliveryEnvelope wrong_origin = envelope;
        wrong_origin.origin_node_id = origin_b;
        const mdbxc::sync::LogicalDeliveryAcknowledgement rejected =
            engine.apply_ordered_logical_delivery_envelope(wrong_origin);
        MDBXC_TEST_ASSERT(!rejected.ok);
        MDBXC_TEST_ASSERT(!rejected.retryable);
        MDBXC_TEST_ASSERT(adapter.apply_calls == 0u);
        conn->disconnect();
    }

    cleanup(path);
}

void test_ordered_logical_delivery_exact_retry_survives_reopen_without_adapter() {
    const std::string path =
        "test_ordered_logical_delivery_retry_without_adapter.mdbx";
    const std::string dbi_name = "logical_ordered_delivery_retry";
    const std::string schema_id = "app.logical_ordered_delivery_retry.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;

    const mdbxc::sync::NodeId local_node = make_node(0x70u);
    const mdbxc::sync::NodeId remote_node = make_node(0x71u);
    const mdbxc::sync::DbId db_uuid = make_node(0xDCu);
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = remote_node;

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = remote_node;
    envelope.origin_sequence = 1u;
    envelope.frame_id = "ordered-retry-without-adapter";
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        mdbxc::sync::LogicalSchemaRef(
            schema_id,
            mdbxc::sync::LogicalTableKind::KeyOrderedMultiValue,
            1u),
        1u, 0u, std::vector<std::uint8_t>()));

    {
        std::shared_ptr<mdbxc::Connection> conn =
            mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, db_uuid);
        engine.register_logical_schema(schema_id, record);
        OrderedDeliveryRequiredAdapter adapter(dbi_name, schema_id);
        engine.register_logical_adapter(adapter);

        const mdbxc::sync::LogicalDeliveryAcknowledgement applied =
            engine.apply_ordered_logical_delivery_envelope(envelope);
        MDBXC_TEST_ASSERT(applied.ok);
        MDBXC_TEST_ASSERT(adapter.apply_calls == 1u);
        conn->disconnect();
    }

    {
        std::shared_ptr<mdbxc::Connection> conn =
            mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, db_uuid);

        const mdbxc::sync::LogicalDeliveryAcknowledgement replay =
            engine.apply_ordered_logical_delivery_envelope(envelope);
        MDBXC_TEST_ASSERT(replay.ok);
        MDBXC_TEST_ASSERT(replay.acknowledged_through == 1u);
        conn->disconnect();
    }

    cleanup(path);
}

void test_ordered_logical_delivery_exact_retry_survives_origin_migration() {
    const std::string path =
        "test_ordered_logical_delivery_retry_after_migration.mdbx";
    const std::string dbi_name = "logical_ordered_delivery_migration";
    const std::string schema_id = "app.logical_ordered_delivery_migration.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId local_node = make_node(0x72u);
    const mdbxc::sync::NodeId origin_a = make_node(0x73u);
    const mdbxc::sync::NodeId origin_b = make_node(0x74u);
    const mdbxc::sync::DbId db_uuid = make_node(0xDDu);
    mdbxc::sync::LogicalSchemaRecord origin_a_record =
        make_key_ordered_multi_value_record(dbi_name);
    origin_a_record.ordered_delivery_origin_node_id = origin_a;
    mdbxc::sync::LogicalSchemaRecord origin_b_record = origin_a_record;
    origin_b_record.ordered_delivery_origin_node_id = origin_b;

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, db_uuid);
    engine.register_logical_schema(schema_id, origin_a_record);
    OrderedDeliveryRequiredAdapter adapter(dbi_name, schema_id);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalDeliveryEnvelope first;
    first.destination_db_uuid = db_uuid;
    first.origin_node_id = origin_a;
    first.origin_sequence = 1u;
    first.frame_id = "ordered-migration-a-1";
    first.frame.changes.push_back(mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, std::vector<std::uint8_t>()));
    const mdbxc::sync::LogicalDeliveryAcknowledgement applied =
        engine.apply_ordered_logical_delivery_envelope(first);
    MDBXC_TEST_ASSERT(applied.ok);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 1u);

    engine.migrate_logical_schema(schema_id, origin_a_record, origin_b_record);

    const mdbxc::sync::LogicalDeliveryAcknowledgement replay =
        engine.apply_ordered_logical_delivery_envelope(first);
    MDBXC_TEST_ASSERT(replay.ok);
    MDBXC_TEST_ASSERT(replay.acknowledged_through == 1u);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 1u);

    mdbxc::sync::LogicalDeliveryEnvelope new_from_old_origin = first;
    new_from_old_origin.origin_sequence = 2u;
    new_from_old_origin.frame_id = "ordered-migration-a-2";
    const mdbxc::sync::LogicalDeliveryAcknowledgement rejected =
        engine.apply_ordered_logical_delivery_envelope(new_from_old_origin);
    MDBXC_TEST_ASSERT(!rejected.ok);
    MDBXC_TEST_ASSERT(!rejected.retryable);
    MDBXC_TEST_ASSERT(adapter.apply_calls == 1u);

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_logical_adapter_requires_schema_v1() {
    const std::string path =
        "test_key_ordered_multi_value_logical_adapter_schema_version.mdbx";
    const std::string dbi_name = "logical_key_ordered_multi_value";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(conn, dbi_name);

    const IntStringOrderedAdapter current(table,
                                          "app.ordered_schema_version.v1");
    MDBXC_TEST_ASSERT(current.schema_ref().schema_version == 1u);

    const std::uint32_t invalid_versions[] = {0u, 2u};
    for (std::size_t i = 0u;
         i < sizeof(invalid_versions) / sizeof(invalid_versions[0]); ++i) {
        bool rejected = false;
        try {
            IntStringOrderedAdapter invalid(
                table, "app.ordered_schema_version.invalid", invalid_versions[i]);
            (void)invalid;
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        MDBXC_TEST_ASSERT(rejected);
    }

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_logical_adapter_replays_append_history() {
    const std::string source_path =
        "test_key_ordered_multi_value_logical_source.mdbx";
    const std::string replica_path =
        "test_key_ordered_multi_value_logical_replica.mdbx";
    const std::string dbi_name = "logical_key_ordered_multi_value";
    const std::string schema_id = "app.logical_key_ordered_multi_value.v1";
    cleanup(source_path);
    cleanup(replica_path);

    mdbxc::Config source_cfg;
    source_cfg.pathname = source_path;
    source_cfg.max_dbs = 16;
    source_cfg.no_subdir = true;
    mdbxc::Config replica_cfg = source_cfg;
    replica_cfg.pathname = replica_path;

    std::shared_ptr<mdbxc::Connection> source =
        mdbxc::Connection::create(source_cfg);
    std::shared_ptr<mdbxc::Connection> replica =
        mdbxc::Connection::create(replica_cfg);

    const mdbxc::sync::NodeId source_node = make_node(0x6Cu);
    const mdbxc::sync::NodeId replica_node = make_node(0x6Du);
    const mdbxc::sync::DbId source_db_uuid = make_node(0xDBu);
    const mdbxc::sync::DbId replica_db_uuid = make_node(0xDCu);
    mdbxc::sync::SyncEngine source_engine(source);
    mdbxc::sync::SyncEngine replica_engine(replica);
    source_engine.initialize_local_identity(source_node, source_db_uuid);
    replica_engine.initialize_local_identity(replica_node, replica_db_uuid);
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = source_node;
    source_engine.register_logical_schema(schema_id, record);
    replica_engine.register_logical_schema(schema_id, record);

    mdbxc::KeyOrderedMultiValueTable<int, std::string> source_table(
        source, dbi_name);
    mdbxc::KeyOrderedMultiValueTable<int, std::string> replica_table(
        replica, dbi_name);
    IntStringOrderedAdapter source_adapter(source_table, schema_id);
    IntStringOrderedAdapter replica_adapter(replica_table, schema_id);
    replica_engine.register_logical_adapter(replica_adapter);

    source_table.append(7, "created");
    source_table.append(7, "created");
    source_table.insert(7, "sent");

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = replica_db_uuid;
    envelope.origin_node_id = source_node;
    envelope.origin_sequence = 1u;
    envelope.frame_id = "ordered-append-history";
    envelope.frame.changes.push_back(
        source_adapter.make_append(7, "created"));
    envelope.frame.changes.push_back(
        source_adapter.make_append(7, "created"));
    envelope.frame.changes.push_back(
        source_adapter.make_insert(7, "sent"));

    const mdbxc::sync::LogicalApplyResult unordered =
        replica_engine.apply_logical_delivery_envelope(envelope);
    MDBXC_TEST_ASSERT(!unordered.ok);
    MDBXC_TEST_ASSERT(replica_table.empty());

    const mdbxc::sync::LogicalDeliveryAcknowledgement applied =
        replica_engine.apply_ordered_logical_delivery_envelope(envelope);
    MDBXC_TEST_ASSERT(applied.ok);
    MDBXC_TEST_ASSERT(applied.acknowledged_through == 1u);
    const std::vector<std::string> values = replica_table.find(7);
    MDBXC_TEST_ASSERT(values.size() == 3u);
    MDBXC_TEST_ASSERT(values[0] == "created");
    MDBXC_TEST_ASSERT(values[1] == "created");
    MDBXC_TEST_ASSERT(values[2] == "sent");

    const mdbxc::sync::LogicalDeliveryAcknowledgement duplicate =
        replica_engine.apply_ordered_logical_delivery_envelope(envelope);
    MDBXC_TEST_ASSERT(duplicate.ok);
    MDBXC_TEST_ASSERT(duplicate.acknowledged_through == 1u);
    MDBXC_TEST_ASSERT(replica_table.count(7) == 3u);

    mdbxc::sync::LogicalDeliveryEnvelope malformed = envelope;
    malformed.origin_sequence = 2u;
    malformed.frame_id = "ordered-append-malformed";
    malformed.frame.changes.clear();
    mdbxc::sync::LogicalChange malformed_change =
        source_adapter.make_append(8, "bad");
    malformed_change.payload.push_back(0xffu);
    malformed.frame.changes.push_back(malformed_change);
    const mdbxc::sync::LogicalDeliveryAcknowledgement rejected =
        replica_engine.apply_ordered_logical_delivery_envelope(malformed);
    MDBXC_TEST_ASSERT(!rejected.ok);
    MDBXC_TEST_ASSERT(replica_table.count(8) == 0u);

    mdbxc::sync::LogicalDeliveryEnvelope second = envelope;
    second.origin_sequence = 2u;
    second.frame_id = "ordered-append-second";
    second.frame.changes.clear();
    second.frame.changes.push_back(source_adapter.make_append(8, "next"));
    const mdbxc::sync::LogicalDeliveryAcknowledgement second_applied =
        replica_engine.apply_ordered_logical_delivery_envelope(second);
    MDBXC_TEST_ASSERT(second_applied.ok);
    MDBXC_TEST_ASSERT(second_applied.acknowledged_through == 2u);
    MDBXC_TEST_ASSERT(replica_table.find(8).size() == 1u);
    MDBXC_TEST_ASSERT(replica_table.find(8)[0] == "next");

    source->disconnect();
    replica->disconnect();
    cleanup(source_path);
    cleanup(replica_path);
}

void test_key_ordered_multi_value_logical_capture_commits_to_outbox() {
    const std::string path =
        "test_key_ordered_multi_value_logical_capture_outbox.mdbx";
    const std::string dbi_name = "logical_key_ordered_multi_value_capture";
    const std::string schema_id =
        "app.logical_key_ordered_multi_value_capture.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x6Eu);
    const mdbxc::sync::DbId local_db_uuid = make_node(0xDDu);
    const mdbxc::sync::DbId destination = make_node(0xDEu);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, local_db_uuid);
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = node;
    engine.register_logical_schema(schema_id, record);

    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringOrderedAdapter adapter(table, schema_id);
    {
        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->append(7, "created");
        session->insert(7, "sent");
        const mdbxc::sync::LogicalDeliveryEnvelope envelope =
            session->commit_to_outbox(engine, destination, destination);
        MDBXC_TEST_ASSERT(envelope.destination_db_uuid == destination);
        MDBXC_TEST_ASSERT(envelope.origin_node_id == node);
        MDBXC_TEST_ASSERT(envelope.origin_sequence == 1u);
        MDBXC_TEST_ASSERT(envelope.frame.changes.size() == 2u);
        MDBXC_TEST_ASSERT(envelope.frame.changes[0].opcode ==
            mdbxc::sync::opcode_value(
                mdbxc::sync::KeyOrderedMultiValueLogicalOpcode::AppendOne));
        MDBXC_TEST_ASSERT(envelope.frame.changes[1].opcode ==
            mdbxc::sync::opcode_value(
                mdbxc::sync::KeyOrderedMultiValueLogicalOpcode::AppendOne));
    }

    const std::vector<std::string> values = table.find(7);
    MDBXC_TEST_ASSERT(values.size() == 2u);
    MDBXC_TEST_ASSERT(values[0] == "created");
    MDBXC_TEST_ASSERT(values[1] == "sent");
    const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending =
        engine.pending_logical_deliveries(destination, destination);
    MDBXC_TEST_ASSERT(pending.size() == 1u);
    MDBXC_TEST_ASSERT(pending[0].frame.changes.size() == 2u);

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_logical_capture_delivers_and_replays() {
    const std::string source_path =
        "test_key_ordered_multi_value_logical_capture_source.mdbx";
    const std::string replica_path =
        "test_key_ordered_multi_value_logical_capture_replica.mdbx";
    const std::string dbi_name = "logical_key_ordered_multi_value_delivery";
    const std::string schema_id =
        "app.logical_key_ordered_multi_value_delivery.v1";
    cleanup(source_path);
    cleanup(replica_path);

    mdbxc::Config source_cfg;
    source_cfg.pathname = source_path;
    source_cfg.max_dbs = 20;
    source_cfg.no_subdir = true;
    mdbxc::Config replica_cfg = source_cfg;
    replica_cfg.pathname = replica_path;

    const mdbxc::sync::NodeId source_node = make_node(0x70u);
    const mdbxc::sync::NodeId replica_node = make_node(0x71u);
    const mdbxc::sync::DbId source_db_uuid = make_node(0xE1u);
    const mdbxc::sync::DbId replica_db_uuid = make_node(0xE2u);
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = source_node;
    mdbxc::sync::LogicalDeliveryEnvelope envelope;

    {
        std::shared_ptr<mdbxc::Connection> source =
            mdbxc::Connection::create(source_cfg);
        std::shared_ptr<mdbxc::Connection> replica =
            mdbxc::Connection::create(replica_cfg);
        mdbxc::sync::SyncEngine source_engine(source);
        mdbxc::sync::SyncEngine replica_engine(replica);
        source_engine.initialize_local_identity(source_node, source_db_uuid);
        replica_engine.initialize_local_identity(replica_node, replica_db_uuid);
        source_engine.register_logical_schema(schema_id, record);
        replica_engine.register_logical_schema(schema_id, record);

        mdbxc::KeyOrderedMultiValueTable<int, std::string> source_table(
            source, dbi_name);
        mdbxc::KeyOrderedMultiValueTable<int, std::string> replica_table(
            replica, dbi_name);
        IntStringOrderedAdapter source_adapter(source_table, schema_id);
        IntStringOrderedAdapter replica_adapter(replica_table, schema_id);
        replica_engine.register_logical_adapter(replica_adapter);

        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            source_adapter.begin_capture_session();
        session->append(11, "first");
        session->append(11, "first");
        session->insert(11, "second");
        envelope = session->commit_to_outbox(source_engine, replica_db_uuid,
                                             replica_node);

        MDBXC_TEST_ASSERT(
            source_engine.pending_logical_deliveries(replica_db_uuid, replica_node).size() ==
            1u);
        mdbxc::sync::DirectLogicalDeliveryPeer peer(replica_engine);
        const mdbxc::sync::LogicalDeliveryDispatchResult dispatched =
            source_engine.deliver_pending_logical_deliveries(
                peer, replica_db_uuid, replica_node);
        MDBXC_TEST_ASSERT(dispatched.ok);
        MDBXC_TEST_ASSERT(dispatched.delivered == 1u);
        MDBXC_TEST_ASSERT(
            source_engine.pending_logical_deliveries(replica_db_uuid, replica_node).empty());
        const std::vector<std::string> values = replica_table.find(11);
        MDBXC_TEST_ASSERT(values.size() == 3u);
        MDBXC_TEST_ASSERT(values[0] == "first");
        MDBXC_TEST_ASSERT(values[1] == "first");
        MDBXC_TEST_ASSERT(values[2] == "second");

        source->disconnect();
        replica->disconnect();
    }

    {
        std::shared_ptr<mdbxc::Connection> replica =
            mdbxc::Connection::create(replica_cfg);
        mdbxc::sync::SyncEngine replica_engine(replica);
        replica_engine.initialize_local_identity(replica_node, replica_db_uuid);
        replica_engine.register_logical_schema(schema_id, record);
        mdbxc::KeyOrderedMultiValueTable<int, std::string> replica_table(
            replica, dbi_name);
        IntStringOrderedAdapter replica_adapter(replica_table, schema_id);
        replica_engine.register_logical_adapter(replica_adapter);

        const mdbxc::sync::LogicalDeliveryAcknowledgement duplicate =
            replica_engine.apply_ordered_logical_delivery_envelope(envelope);
        MDBXC_TEST_ASSERT(duplicate.ok);
        MDBXC_TEST_ASSERT(duplicate.acknowledged_through ==
                          envelope.origin_sequence);
        const std::vector<std::string> values = replica_table.find(11);
        MDBXC_TEST_ASSERT(values.size() == 3u);
        MDBXC_TEST_ASSERT(values[0] == "first");
        MDBXC_TEST_ASSERT(values[1] == "first");
        MDBXC_TEST_ASSERT(values[2] == "second");
        replica->disconnect();
    }

    cleanup(source_path);
    cleanup(replica_path);
}

void test_key_ordered_multi_value_logical_capture_rejects_wrong_origin() {
    const std::string path =
        "test_key_ordered_multi_value_logical_capture_wrong_origin.mdbx";
    const std::string dbi_name =
        "logical_key_ordered_multi_value_capture_wrong_origin";
    const std::string schema_id =
        "app.logical_key_ordered_multi_value_capture_wrong_origin.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId local_node = make_node(0x72u);
    const mdbxc::sync::NodeId other_node = make_node(0x73u);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, make_node(0xE3u));
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = other_node;
    engine.register_logical_schema(schema_id, record);

    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringOrderedAdapter adapter(table, schema_id);
    bool rejected = false;
    try {
        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        (void)session;
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    MDBXC_TEST_ASSERT(rejected);
    MDBXC_TEST_ASSERT(table.empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_logical_capture_rolls_back_outbox_failure() {
    const std::string path =
        "test_key_ordered_multi_value_logical_capture_outbox_failure.mdbx";
    const std::string dbi_name =
        "logical_key_ordered_multi_value_capture_failure";
    const std::string schema_id =
        "app.logical_key_ordered_multi_value_capture_failure.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x6Fu);
    const mdbxc::sync::DbId destination = make_node(0xDFu);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xE0u));
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = node;
    engine.register_logical_schema(schema_id, record);

    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringOrderedAdapter adapter(table, schema_id);
    ThrowingLogicalDeliveryOutbox outbox;
    bool outbox_failure = false;
    bool commit_rejected = false;
    bool retry_rejected = false;
    {
        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->append(8, "eight");
        try {
            session->commit_to_outbox(outbox, destination, destination);
        } catch (const std::runtime_error&) {
            outbox_failure = true;
        }
        MDBXC_TEST_ASSERT(session->pending_size() == 0u);

        std::vector<mdbxc::sync::LogicalChange> changes;
        try {
            session->commit(changes);
        } catch (const std::logic_error&) {
            commit_rejected = true;
        }
        try {
            session->commit_to_outbox(outbox, destination, destination);
        } catch (const std::logic_error&) {
            retry_rejected = true;
        }
        MDBXC_TEST_ASSERT(changes.empty());
    }

    MDBXC_TEST_ASSERT(outbox_failure);
    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(retry_rejected);
    MDBXC_TEST_ASSERT(table.empty());
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(destination, destination).empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_logical_adapter_rejects_malformed_payloads() {
    const std::string path =
        "test_key_ordered_multi_value_logical_adapter_malformed.mdbx";
    const std::string dbi_name =
        "logical_key_ordered_multi_value_malformed";
    const std::string schema_id =
        "app.logical_key_ordered_multi_value_malformed.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId local_node = make_node(0x75u);
    const mdbxc::sync::NodeId remote_node = make_node(0x76u);
    const mdbxc::sync::DbId db_uuid = make_node(0xE4u);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, db_uuid);
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = remote_node;
    engine.register_logical_schema(schema_id, record);

    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringOrderedAdapter adapter(table, schema_id);
    engine.register_logical_adapter(adapter);

    const mdbxc::sync::LogicalChange valid =
        adapter.make_append(9, "valid");
    std::vector<mdbxc::sync::LogicalChange> malformed;

    mdbxc::sync::LogicalChange truncated_length = valid;
    truncated_length.payload.resize(3u);
    malformed.push_back(truncated_length);

    mdbxc::sync::LogicalChange truncated_value = valid;
    truncated_value.payload.pop_back();
    malformed.push_back(truncated_value);

    mdbxc::sync::LogicalChange oversized_blob = valid;
    oversized_blob.payload[0] = 0xffu;
    oversized_blob.payload[1] = 0xffu;
    oversized_blob.payload[2] = 0xffu;
    oversized_blob.payload[3] = 0xffu;
    malformed.push_back(oversized_blob);

    mdbxc::sync::LogicalChange trailing_bytes = valid;
    trailing_bytes.payload.push_back(0xffu);
    malformed.push_back(trailing_bytes);

    for (std::size_t i = 0; i < malformed.size(); ++i) {
        mdbxc::sync::LogicalDeliveryEnvelope envelope;
        envelope.destination_db_uuid = db_uuid;
        envelope.origin_node_id = remote_node;
        envelope.origin_sequence = 1u;
        envelope.frame_id = "ordered-malformed-" + std::to_string(i);
        envelope.frame.changes.push_back(malformed[i]);
        const mdbxc::sync::LogicalDeliveryAcknowledgement rejected =
            engine.apply_ordered_logical_delivery_envelope(envelope);
        MDBXC_TEST_ASSERT(!rejected.ok);
        MDBXC_TEST_ASSERT(!rejected.retryable);
        MDBXC_TEST_ASSERT(table.empty());
        {
            mdbxc::Transaction txn =
                conn->transaction(mdbxc::TransactionMode::READ_ONLY);
            mdbxc::sync::LogicalDeliveryStore delivery(conn->env_handle());
            delivery.open(txn.handle());
            MDBXC_TEST_ASSERT(!delivery.contains(txn.handle(), envelope));
            txn.rollback();
        }
    }

    mdbxc::sync::LogicalDeliveryEnvelope valid_envelope;
    valid_envelope.destination_db_uuid = db_uuid;
    valid_envelope.origin_node_id = remote_node;
    valid_envelope.origin_sequence = 1u;
    valid_envelope.frame_id = "ordered-malformed-valid";
    valid_envelope.frame.changes.push_back(valid);
    const mdbxc::sync::LogicalDeliveryAcknowledgement applied =
        engine.apply_ordered_logical_delivery_envelope(valid_envelope);
    MDBXC_TEST_ASSERT(applied.ok);
    MDBXC_TEST_ASSERT(applied.acknowledged_through == 1u);
    MDBXC_TEST_ASSERT(table.find(9).size() == 1u);
    MDBXC_TEST_ASSERT(table.find(9)[0] == "valid");

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_logical_capture_discards_destructor_rollback() {
    const std::string path =
        "test_key_ordered_multi_value_logical_capture_destructor_rollback.mdbx";
    const std::string dbi_name =
        "logical_key_ordered_multi_value_capture_destructor";
    const std::string schema_id =
        "app.logical_key_ordered_multi_value_capture_destructor.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x77u);
    const mdbxc::sync::DbId destination = make_node(0xE5u);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xE6u));
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = node;
    engine.register_logical_schema(schema_id, record);

    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringOrderedAdapter adapter(table, schema_id);
    {
        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->append(10, "discarded");
        MDBXC_TEST_ASSERT(session->pending_size() == 1u);
    }

    MDBXC_TEST_ASSERT(table.empty());
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(destination, destination).empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_logical_capture_rolls_back_precommit_failure() {
    const std::string path =
        "test_key_ordered_multi_value_logical_capture_precommit_failure.mdbx";
    const std::string dbi_name =
        "logical_key_ordered_multi_value_capture_precommit";
    const std::string schema_id =
        "app.logical_key_ordered_multi_value_capture_precommit.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x78u);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xE7u));
    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record(dbi_name);
    record.ordered_delivery_origin_node_id = node;
    engine.register_logical_schema(schema_id, record);

    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringOrderedAdapter adapter(table, schema_id);
    ThrowingFlushSink sink;
    conn->attach_sync_capture(&sink);

    bool commit_failed = false;
    bool retry_rejected = false;
    {
        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->append(11, "rolled-back");
        std::vector<mdbxc::sync::LogicalChange> changes;
        try {
            session->commit(changes);
        } catch (const std::runtime_error&) {
            commit_failed = true;
        }
        MDBXC_TEST_ASSERT(changes.empty());
        MDBXC_TEST_ASSERT(session->pending_size() == 0u);
        try {
            session->commit(changes);
        } catch (const std::logic_error&) {
            retry_rejected = true;
        }
    }
    conn->detach_sync_capture();

    MDBXC_TEST_ASSERT(commit_failed);
    MDBXC_TEST_ASSERT(retry_rejected);
    MDBXC_TEST_ASSERT(table.empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_logical_capture_rejects_invalid_marker() {
    const std::string path =
        "test_key_ordered_multi_value_logical_capture_invalid_marker.mdbx";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x79u);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xE8u));

    mdbxc::KeyOrderedMultiValueTable<int, std::string> missing_table(
        conn, "logical_key_ordered_multi_value_marker_missing");
    IntStringOrderedAdapter missing_adapter(
        missing_table, "app.logical_key_ordered_multi_value_marker_missing.v1");
    bool missing_rejected = false;
    try {
        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            missing_adapter.begin_capture_session();
    } catch (const std::runtime_error&) {
        missing_rejected = true;
    }
    MDBXC_TEST_ASSERT(missing_rejected);
    MDBXC_TEST_ASSERT(missing_table.empty());

    const std::string stale_dbi = "logical_key_ordered_multi_value_marker_stale";
    const std::string stale_schema =
        "app.logical_key_ordered_multi_value_marker_stale.v1";
    mdbxc::sync::LogicalSchemaRecord stale_v1 =
        make_key_ordered_multi_value_record(stale_dbi, 1u);
    stale_v1.ordered_delivery_origin_node_id = node;
    mdbxc::sync::LogicalSchemaRecord stale_v2 = stale_v1;
    stale_v2.schema_version = 2u;
    engine.register_logical_schema(stale_schema, stale_v1);
    engine.migrate_logical_schema(stale_schema, stale_v1, stale_v2);
    mdbxc::KeyOrderedMultiValueTable<int, std::string> stale_table(
        conn, stale_dbi);
    IntStringOrderedAdapter stale_adapter(stale_table, stale_schema, 1u);
    bool stale_rejected = false;
    try {
        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            stale_adapter.begin_capture_session();
    } catch (const std::runtime_error&) {
        stale_rejected = true;
    }
    MDBXC_TEST_ASSERT(stale_rejected);
    MDBXC_TEST_ASSERT(stale_table.empty());

    const std::string actual_dbi =
        "logical_key_ordered_multi_value_marker_actual";
    const std::string marker_dbi =
        "logical_key_ordered_multi_value_marker_other";
    const std::string mismatch_schema =
        "app.logical_key_ordered_multi_value_marker_mismatch.v1";
    mdbxc::sync::LogicalSchemaRecord mismatch =
        make_key_ordered_multi_value_record(marker_dbi);
    mismatch.ordered_delivery_origin_node_id = node;
    engine.register_logical_schema(mismatch_schema, mismatch);
    mdbxc::KeyOrderedMultiValueTable<int, std::string> mismatch_table(
        conn, actual_dbi);
    IntStringOrderedAdapter mismatch_adapter(mismatch_table, mismatch_schema);
    bool mismatch_rejected = false;
    try {
        std::unique_ptr<IntStringOrderedAdapter::LogicalCaptureSession> session =
            mismatch_adapter.begin_capture_session();
    } catch (const std::runtime_error&) {
        mismatch_rejected = true;
    }
    MDBXC_TEST_ASSERT(mismatch_rejected);
    MDBXC_TEST_ASSERT(mismatch_table.empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_adapter_applies_multiset_operations() {
    const std::string path =
        "test_key_multi_value_logical_adapter_engine.mdbx";
    const std::string dbi_name = "logical_key_multi_value_engine";
    const std::string schema_id = "app.logical_key_multi_value_engine.v2";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x4D), make_node(0xD5));
    engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name, 2u));

    mdbxc::KeyMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringMultiAdapter adapter(table, schema_id, 2u);
    engine.register_logical_adapter(adapter);

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_insert_one(7, "seven"));
    changes.push_back(adapter.make_insert_one(7, "seven"));
    changes.push_back(adapter.make_insert_one(7, "other"));
    mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(table.count(7) == 3u);
    MDBXC_TEST_ASSERT(table.count(7, "seven") == 2u);
    MDBXC_TEST_ASSERT(table.count(7, "other") == 1u);

    changes.clear();
    changes.push_back(adapter.make_erase_one_value(7, "seven"));
    result = engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(table.count(7, "seven") == 1u);
    MDBXC_TEST_ASSERT(table.count(7, "other") == 1u);

    changes.clear();
    changes.push_back(adapter.make_erase_all_values(7, "seven"));
    result = engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(table.count(7, "seven") == 0u);
    MDBXC_TEST_ASSERT(table.count(7, "other") == 1u);

    changes.clear();
    changes.push_back(adapter.make_erase_key(7));
    result = engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(table.count(7) == 0u);

    changes.clear();
    changes.push_back(adapter.make_insert_one(8, "eight"));
    changes.push_back(adapter.make_clear());
    result = engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(table.count() == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_adapter_rejects_invalid_payload() {
    const std::string path =
        "test_key_multi_value_logical_adapter_malformed.mdbx";
    const std::string dbi_name = "logical_key_multi_value_malformed";
    const std::string schema_id = "app.logical_key_multi_value_malformed.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x4E), make_node(0xD6));
    engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name));

    mdbxc::KeyMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringMultiAdapter adapter(table, schema_id);
    engine.register_logical_adapter(adapter);

    table.insert(77, "keep");

    std::vector<mdbxc::sync::LogicalChange> malformed_changes;
    mdbxc::sync::LogicalChange truncated_length =
        adapter.make_insert_one(5, "five");
    truncated_length.payload.resize(3u);
    malformed_changes.push_back(truncated_length);

    mdbxc::sync::LogicalChange truncated_pair =
        adapter.make_insert_one(5, "five");
    truncated_pair.payload.pop_back();
    malformed_changes.push_back(truncated_pair);

    mdbxc::sync::LogicalChange oversized_blob =
        adapter.make_insert_one(5, "five");
    oversized_blob.payload.assign(4u, 0xffu);
    malformed_changes.push_back(oversized_blob);

    mdbxc::sync::LogicalChange trailing_bytes =
        adapter.make_insert_one(5, "five");
    trailing_bytes.payload.push_back(0xffu);
    malformed_changes.push_back(trailing_bytes);

    mdbxc::sync::LogicalChange payload_clear = adapter.make_clear();
    payload_clear.payload.push_back(0u);
    malformed_changes.push_back(payload_clear);

    mdbxc::sync::LogicalChange unknown_opcode = adapter.make_clear();
    unknown_opcode.opcode = 99u;
    malformed_changes.push_back(unknown_opcode);

    for (std::size_t i = 0u; i < malformed_changes.size(); ++i) {
        std::vector<mdbxc::sync::LogicalChange> changes;
        changes.push_back(malformed_changes[i]);
        const mdbxc::sync::LogicalApplyResult result =
            engine.apply_logical_changes(changes);
        MDBXC_TEST_ASSERT(!result.ok);
        MDBXC_TEST_ASSERT(result.error.find("payload") != std::string::npos ||
                          result.error.find("opcode") != std::string::npos);
        MDBXC_TEST_ASSERT(table.count() == 1u);
        MDBXC_TEST_ASSERT(table.count(77, "keep") == 1u);
    }

    bool v1_make_rejected = false;
    try {
        (void)adapter.make_erase_one_value(77, "keep");
    } catch (const std::logic_error&) {
        v1_make_rejected = true;
    }
    MDBXC_TEST_ASSERT(v1_make_rejected);
    IntStringMultiAdapter v2_adapter(
        table, "app.logical_key_multi_value_malformed.v2", 2u);
    mdbxc::sync::LogicalChange v1_exact_one =
        v2_adapter.make_erase_one_value(77, "keep");
    v1_exact_one.schema = adapter.schema_ref();
    std::vector<mdbxc::sync::LogicalChange> v1_changes;
    v1_changes.push_back(v1_exact_one);
    const mdbxc::sync::LogicalApplyResult v1_result =
        engine.apply_logical_changes(v1_changes);
    MDBXC_TEST_ASSERT(!v1_result.ok);
    MDBXC_TEST_ASSERT(table.count(77, "keep") == 1u);

    std::vector<mdbxc::sync::LogicalChange> v2_changes;
    v2_changes.push_back(v2_adapter.make_erase_one_value(77, "keep"));
    const mdbxc::sync::LogicalApplyResult v2_result =
        engine.apply_logical_changes(v2_changes);
    MDBXC_TEST_ASSERT(!v2_result.ok);
    MDBXC_TEST_ASSERT(table.count(77, "keep") == 1u);

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_capture_session_commits_typed_writes() {
    const std::string path =
        "test_key_multi_value_logical_adapter_session.mdbx";
    const std::string dbi_name = "logical_key_multi_value_session";
    const std::string schema_id = "app.logical_key_multi_value_session.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x4F);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xD7));
    engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name));

    mdbxc::KeyMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringMultiAdapter adapter(table, schema_id);
    mdbxc::sync::ThreadLocalChangeAccumulator raw_capture(conn);
    conn->attach_sync_capture(&raw_capture);

    std::vector<mdbxc::sync::LogicalChange> changes;
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->insert(1, "one");
        session->insert(1, "one");
        session->insert(2, "two");
        MDBXC_TEST_ASSERT(session->erase(1, "one") == 2u);
        MDBXC_TEST_ASSERT(session->erase(2));
        session->clear();
        MDBXC_TEST_ASSERT(session->pending_size() == 6u);
        session->commit(changes);
    }
    conn->detach_sync_capture();

    MDBXC_TEST_ASSERT(changes.size() == 6u);
    MDBXC_TEST_ASSERT(changes[0].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::InsertOne));
    MDBXC_TEST_ASSERT(changes[3].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::EraseAllValues));
    MDBXC_TEST_ASSERT(changes[4].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::EraseKey));
    MDBXC_TEST_ASSERT(changes[5].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::Clear));
    MDBXC_TEST_ASSERT(table.count() == 0u);

    std::vector<mdbxc::KeyMultiValueTable<int, std::string>::value_type>
        appended;
    appended.push_back(std::make_pair(3, std::string("three")));
    appended.push_back(std::make_pair(3, std::string("three")));
    std::vector<mdbxc::sync::LogicalChange> append_changes;
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->append(appended);
        session->commit(append_changes);
    }
    MDBXC_TEST_ASSERT(append_changes.size() == 2u);
    MDBXC_TEST_ASSERT(append_changes[0].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::InsertOne));
    MDBXC_TEST_ASSERT(append_changes[1].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::InsertOne));
    MDBXC_TEST_ASSERT(table.count(3, "three") == 2u);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::ChangeLogStore changelog(conn->env_handle());
        changelog.open(txn.handle());
        MDBXC_TEST_ASSERT(!changelog.contains(txn.handle(), node, 1));
    }

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_capture_session_reconciles_multiplicity() {
    const std::string source_path =
        "test_key_multi_value_logical_adapter_reconcile_source.mdbx";
    const std::string replica_path =
        "test_key_multi_value_logical_adapter_reconcile_replica.mdbx";
    const std::string dbi_name = "logical_key_multi_value_reconcile";
    const std::string schema_id = "app.logical_key_multi_value_reconcile.v2";
    cleanup(source_path);
    cleanup(replica_path);

    mdbxc::Config source_config;
    source_config.pathname = source_path;
    source_config.max_dbs = 16;
    source_config.no_subdir = true;
    const std::shared_ptr<mdbxc::Connection> source =
        mdbxc::Connection::create(source_config);
    mdbxc::Config replica_config = source_config;
    replica_config.pathname = replica_path;
    const std::shared_ptr<mdbxc::Connection> replica =
        mdbxc::Connection::create(replica_config);

    mdbxc::sync::SyncEngine source_engine(source);
    source_engine.initialize_local_identity(make_node(0x61), make_node(0xE1));
    source_engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name, 2u));
    mdbxc::sync::SyncEngine replica_engine(replica);
    replica_engine.initialize_local_identity(make_node(0x62), make_node(0xE2));
    replica_engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name, 2u));

    mdbxc::KeyMultiValueTable<int, std::string> source_table(source, dbi_name);
    mdbxc::KeyMultiValueTable<int, std::string> replica_table(replica, dbi_name);
    IntStringMultiAdapter source_adapter(source_table, schema_id, 2u);
    IntStringMultiAdapter replica_adapter(replica_table, schema_id, 2u);
    source_engine.register_logical_adapter(source_adapter);
    replica_engine.register_logical_adapter(replica_adapter);

    source_table.insert(1, "same");
    source_table.insert(1, "same");
    source_table.insert(2, "remove");
    replica_table.insert(1, "same");
    replica_table.insert(1, "same");
    replica_table.insert(2, "remove");

    std::vector<mdbxc::sync::LogicalChange> changes;
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            source_adapter.begin_capture_session();
        std::vector<mdbxc::KeyMultiValueTable<int, std::string>::value_type>
            desired;
        desired.push_back(std::make_pair(1, std::string("same")));
        desired.push_back(std::make_pair(1, std::string("other")));
        desired.push_back(std::make_pair(3, std::string("new")));
        session->reconcile(desired);
        session->commit(changes);
    }

    bool captured_erase_one = false;
    for (std::size_t i = 0u; i < changes.size(); ++i) {
        if (changes[i].opcode == mdbxc::sync::opcode_value(
                mdbxc::sync::KeyMultiValueLogicalOpcode::EraseOneValue)) {
            captured_erase_one = true;
        }
    }
    MDBXC_TEST_ASSERT(captured_erase_one);

    MDBXC_TEST_ASSERT(source_table.count(1, "same") == 1u);
    MDBXC_TEST_ASSERT(source_table.count(1, "other") == 1u);
    MDBXC_TEST_ASSERT(source_table.count(2) == 0u);
    MDBXC_TEST_ASSERT(source_table.count(3, "new") == 1u);
    const mdbxc::sync::LogicalApplyResult result =
        replica_engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(replica_table.count(1, "same") == 1u);
    MDBXC_TEST_ASSERT(replica_table.count(1, "other") == 1u);
    MDBXC_TEST_ASSERT(replica_table.count(2) == 0u);
    MDBXC_TEST_ASSERT(replica_table.count(3, "new") == 1u);

    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            source_adapter.begin_capture_session();
        std::vector<mdbxc::KeyMultiValueTable<int, std::string>::value_type>
            desired;
        desired.push_back(std::make_pair(1, std::string("same")));
        desired.push_back(std::make_pair(1, std::string("other")));
        desired.push_back(std::make_pair(3, std::string("new")));
        session->reconcile(desired);
        std::vector<mdbxc::sync::LogicalChange> no_op_changes;
        session->commit(no_op_changes);
        MDBXC_TEST_ASSERT(no_op_changes.empty());
    }

    source->disconnect();
    replica->disconnect();
    cleanup(source_path);
    cleanup(replica_path);
}

void test_key_multi_value_logical_capture_session_appends_and_erases_bounded_range() {
    const std::string source_path =
        "test_key_multi_value_logical_adapter_range_source.mdbx";
    const std::string replica_path =
        "test_key_multi_value_logical_adapter_range_replica.mdbx";
    const std::string dbi_name = "logical_key_multi_value_range";
    const std::string schema_id = "app.logical_key_multi_value_range.v3";
    cleanup(source_path);
    cleanup(replica_path);

    mdbxc::Config source_config;
    source_config.pathname = source_path;
    source_config.max_dbs = 16;
    source_config.no_subdir = true;
    const std::shared_ptr<mdbxc::Connection> source =
        mdbxc::Connection::create(source_config);
    mdbxc::Config replica_config = source_config;
    replica_config.pathname = replica_path;
    const std::shared_ptr<mdbxc::Connection> replica =
        mdbxc::Connection::create(replica_config);

    mdbxc::sync::SyncEngine source_engine(source);
    source_engine.initialize_local_identity(make_node(0x66), make_node(0xE6));
    source_engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name, 3u));
    mdbxc::sync::SyncEngine replica_engine(replica);
    replica_engine.initialize_local_identity(make_node(0x67), make_node(0xE7));
    replica_engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name, 3u));

    mdbxc::KeyMultiValueTable<int, std::string> source_table(source, dbi_name);
    mdbxc::KeyMultiValueTable<int, std::string> replica_table(replica, dbi_name);
    IntStringMultiAdapter source_adapter(source_table, schema_id, 3u);
    IntStringMultiAdapter replica_adapter(replica_table, schema_id, 3u);
    source_engine.register_logical_adapter(source_adapter);
    replica_engine.register_logical_adapter(replica_adapter);

    source_table.insert(1, "one");
    source_table.insert(2, "two");
    source_table.insert(2, "two");
    source_table.insert(3, "three");
    source_table.insert(4, "four");
    replica_table.insert(1, "one");
    replica_table.insert(2, "two");
    replica_table.insert(2, "two");
    replica_table.insert(3, "three");
    replica_table.insert(4, "four");

    std::vector<mdbxc::KeyMultiValueTable<int, std::string>::value_type>
        appended;
    appended.push_back(std::make_pair(3, std::string("three-extra")));
    appended.push_back(std::make_pair(5, std::string("five")));

    std::vector<mdbxc::sync::LogicalChange> changes;
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            source_adapter.begin_capture_session();
        session->append(appended);
        MDBXC_TEST_ASSERT(session->erase_range(2, 3, 4u) == 4u);
        session->commit(changes);
    }

    MDBXC_TEST_ASSERT(changes.size() == 4u);
    MDBXC_TEST_ASSERT(changes[0].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::InsertOne));
    MDBXC_TEST_ASSERT(changes[1].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::InsertOne));
    MDBXC_TEST_ASSERT(changes[2].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::EraseKey));
    MDBXC_TEST_ASSERT(changes[3].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::EraseKey));
    MDBXC_TEST_ASSERT(source_table.count() == 3u);
    MDBXC_TEST_ASSERT(source_table.count(1, "one") == 1u);
    MDBXC_TEST_ASSERT(source_table.count(4, "four") == 1u);
    MDBXC_TEST_ASSERT(source_table.count(5, "five") == 1u);

    const mdbxc::sync::LogicalApplyResult result =
        replica_engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(replica_table.count() == source_table.count());
    MDBXC_TEST_ASSERT(replica_table.count(1, "one") ==
                      source_table.count(1, "one"));
    MDBXC_TEST_ASSERT(replica_table.count(2) == source_table.count(2));
    MDBXC_TEST_ASSERT(replica_table.count(3) == source_table.count(3));
    MDBXC_TEST_ASSERT(replica_table.count(4, "four") ==
                      source_table.count(4, "four"));
    MDBXC_TEST_ASSERT(replica_table.count(5, "five") ==
                      source_table.count(5, "five"));
    MDBXC_TEST_ASSERT(replica_table.count(2) == 0u);
    MDBXC_TEST_ASSERT(replica_table.count(3) == 0u);

    source->disconnect();
    replica->disconnect();
    cleanup(source_path);
    cleanup(replica_path);
}

void test_key_multi_value_logical_range_bound_rolls_back_before_mutation() {
    const std::string path =
        "test_key_multi_value_logical_adapter_range_bound.mdbx";
    const std::string dbi_name = "logical_key_multi_value_range_bound";
    const std::string schema_id = "app.logical_key_multi_value_range_bound.v3";
    cleanup(path);

    mdbxc::Config config;
    config.pathname = path;
    config.max_dbs = 16;
    config.no_subdir = true;
    const std::shared_ptr<mdbxc::Connection> connection =
        mdbxc::Connection::create(config);
    mdbxc::sync::SyncEngine engine(connection);
    engine.initialize_local_identity(make_node(0x68), make_node(0xE8));
    engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name, 3u));
    mdbxc::KeyMultiValueTable<int, std::string> table(connection, dbi_name);
    IntStringMultiAdapter adapter(table, schema_id, 3u);

    table.insert(1, "one");
    table.insert(1, "one");
    table.insert(2, "two");

    std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
        adapter.begin_capture_session();
    bool bound_rejected = false;
    try {
        (void)session->erase_range(1, 2, 2u);
    } catch (const std::length_error&) {
        bound_rejected = true;
    }
    MDBXC_TEST_ASSERT(bound_rejected);
    MDBXC_TEST_ASSERT(table.count(1, "one") == 2u);
    MDBXC_TEST_ASSERT(table.count(2, "two") == 1u);
    MDBXC_TEST_ASSERT(session->pending_size() == 0u);

    std::vector<mdbxc::sync::LogicalChange> changes;
    bool commit_rejected = false;
    try {
        session->commit(changes);
    } catch (const std::logic_error&) {
        commit_rejected = true;
    }
    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(changes.empty());

    connection->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_range_boundaries_and_schema_rejection() {
    const std::string path =
        "test_key_multi_value_logical_adapter_range_boundaries.mdbx";
    const std::string v3_dbi_name = "logical_key_multi_value_range_v3";
    const std::string v2_dbi_name = "logical_key_multi_value_range_v2";
    const std::string v3_schema_id =
        "app.logical_key_multi_value_range_boundaries.v3";
    const std::string v2_schema_id =
        "app.logical_key_multi_value_range_boundaries.v2";
    cleanup(path);

    mdbxc::Config config;
    config.pathname = path;
    config.max_dbs = 16;
    config.no_subdir = true;
    const std::shared_ptr<mdbxc::Connection> connection =
        mdbxc::Connection::create(config);
    mdbxc::sync::SyncEngine engine(connection);
    engine.initialize_local_identity(make_node(0x69), make_node(0xE9));
    engine.register_logical_schema(
        v3_schema_id, make_key_multi_value_record(v3_dbi_name, 3u));
    engine.register_logical_schema(
        v2_schema_id, make_key_multi_value_record(v2_dbi_name, 2u));
    mdbxc::KeyMultiValueTable<int, std::string> v3_table(
        connection, v3_dbi_name);
    mdbxc::KeyMultiValueTable<int, std::string> v2_table(
        connection, v2_dbi_name);
    IntStringMultiAdapter v3_adapter(v3_table, v3_schema_id, 3u);
    IntStringMultiAdapter v2_adapter(v2_table, v2_schema_id, 2u);

    v3_table.insert(1, "one");
    v3_table.insert(1, "one");
    v3_table.insert(2, "two");
    std::vector<mdbxc::sync::LogicalChange> exact_changes;
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            v3_adapter.begin_capture_session();
        MDBXC_TEST_ASSERT(session->erase_range(1, 2, 3u) == 3u);
        session->commit(exact_changes);
    }
    MDBXC_TEST_ASSERT(exact_changes.size() == 2u);
    MDBXC_TEST_ASSERT(v3_table.count() == 0u);

    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            v3_adapter.begin_capture_session();
        std::vector<mdbxc::sync::LogicalChange> empty_changes;
        MDBXC_TEST_ASSERT(session->erase_range(10, 20, 0u) == 0u);
        session->commit(empty_changes);
        MDBXC_TEST_ASSERT(empty_changes.empty());
    }
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            v3_adapter.begin_capture_session();
        std::vector<mdbxc::sync::LogicalChange> inverted_changes;
        MDBXC_TEST_ASSERT(session->erase_range(2, 1, 0u) == 0u);
        session->commit(inverted_changes);
        MDBXC_TEST_ASSERT(inverted_changes.empty());
    }

    v3_table.insert(4, "four");
    std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> bounded_session =
        v3_adapter.begin_capture_session();
    bool zero_bound_rejected = false;
    try {
        (void)bounded_session->erase_range(4, 4, 0u);
    } catch (const std::length_error&) {
        zero_bound_rejected = true;
    }
    MDBXC_TEST_ASSERT(zero_bound_rejected);
    MDBXC_TEST_ASSERT(v3_table.count(4, "four") == 1u);

    v2_table.insert(7, "seven");
    std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> v2_session =
        v2_adapter.begin_capture_session();
    bool v2_rejected = false;
    try {
        (void)v2_session->erase_range(7, 7, 1u);
    } catch (const std::logic_error&) {
        v2_rejected = true;
    }
    MDBXC_TEST_ASSERT(v2_rejected);
    MDBXC_TEST_ASSERT(v2_table.count(7, "seven") == 1u);
    MDBXC_TEST_ASSERT(v2_session->pending_size() == 0u);

    std::vector<mdbxc::sync::LogicalChange> v2_changes;
    bool v2_commit_rejected = false;
    try {
        v2_session->commit(v2_changes);
    } catch (const std::logic_error&) {
        v2_commit_rejected = true;
    }
    MDBXC_TEST_ASSERT(v2_commit_rejected);
    MDBXC_TEST_ASSERT(v2_changes.empty());

    connection->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_reconcile_rolls_back_late_codec_failure() {
    const std::string path =
        "test_key_multi_value_logical_adapter_reconcile_codec_failure.mdbx";
    const std::string dbi_name = "logical_key_multi_value_reconcile_failure";
    const std::string schema_id =
        "app.logical_key_multi_value_reconcile_failure.v2";
    cleanup(path);

    mdbxc::Config config;
    config.pathname = path;
    config.max_dbs = 16;
    config.no_subdir = true;
    const std::shared_ptr<mdbxc::Connection> connection =
        mdbxc::Connection::create(config);
    mdbxc::sync::SyncEngine engine(connection);
    engine.initialize_local_identity(make_node(0x63), make_node(0xE3));
    engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name, 2u));
    mdbxc::KeyMultiValueTable<int, std::string> table(connection, dbi_name);
    LateFailMultiAdapter adapter(table, schema_id, 2u);
    table.insert(1, "old");

    std::unique_ptr<LateFailMultiAdapter::LogicalCaptureSession> session =
        adapter.begin_capture_session();
    std::vector<mdbxc::KeyMultiValueTable<int, std::string>::value_type>
        desired;
    desired.push_back(std::make_pair(1, std::string("good")));
    desired.push_back(std::make_pair(2, std::string("fail")));
    LateFailStringCodec::fail_on_value = true;
    bool caught = false;
    try {
        session->reconcile(desired);
    } catch (const std::runtime_error&) {
        caught = true;
    }
    LateFailStringCodec::fail_on_value = false;
    MDBXC_TEST_ASSERT(caught);
    MDBXC_TEST_ASSERT(table.count(1, "old") == 1u);
    MDBXC_TEST_ASSERT(table.count() == 1u);
    std::vector<mdbxc::sync::LogicalChange> changes;
    bool commit_rejected = false;
    try {
        session->commit(changes);
    } catch (const std::logic_error&) {
        commit_rejected = true;
    }
    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(changes.empty());
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(
        make_node(0xE4), make_node(0xE4)).empty());

    connection->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_capture_session_commits_to_outbox() {
    const std::string path =
        "test_key_multi_value_logical_adapter_session_outbox.mdbx";
    const std::string dbi_name = "logical_key_multi_value_session_outbox";
    const std::string schema_id =
        "app.logical_key_multi_value_session_outbox.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x50);
    const mdbxc::sync::DbId destination = make_node(0xD8);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xD8));
    engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name));

    mdbxc::KeyMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringMultiAdapter adapter(table, schema_id);
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->insert(7, "seven");
        const mdbxc::sync::LogicalDeliveryEnvelope envelope =
            session->commit_to_outbox(engine, destination, destination);
        MDBXC_TEST_ASSERT(envelope.destination_db_uuid == destination);
        MDBXC_TEST_ASSERT(envelope.origin_node_id == node);
        MDBXC_TEST_ASSERT(envelope.origin_sequence == 1u);
    }

    MDBXC_TEST_ASSERT(table.count(7, "seven") == 1u);
    const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending =
        engine.pending_logical_deliveries(destination, destination);
    MDBXC_TEST_ASSERT(pending.size() == 1u);
    MDBXC_TEST_ASSERT(pending[0].frame.changes.size() == 1u);
    MDBXC_TEST_ASSERT(pending[0].frame.changes[0].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyMultiValueLogicalOpcode::InsertOne));

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_capture_session_rolls_back_on_outbox_failure() {
    const std::string path =
        "test_key_multi_value_logical_adapter_session_outbox_failure.mdbx";
    const std::string dbi_name =
        "logical_key_multi_value_session_outbox_failure";
    const std::string schema_id =
        "app.logical_key_multi_value_session_outbox_failure.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x53), make_node(0xDA));
    engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name));

    mdbxc::KeyMultiValueTable<int, std::string> table(conn, dbi_name);
    IntStringMultiAdapter adapter(table, schema_id);
    ThrowingLogicalDeliveryOutbox outbox;
    bool caught = false;
    bool commit_rejected = false;
    bool retry_rejected = false;
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->insert(8, "eight");
        try {
            session->commit_to_outbox(outbox, make_node(0xDB), make_node(0xDB));
        } catch (const std::runtime_error&) {
            caught = true;
        }
        MDBXC_TEST_ASSERT(session->pending_size() == 0u);

        std::vector<mdbxc::sync::LogicalChange> changes;
        try {
            session->commit(changes);
        } catch (const std::logic_error&) {
            commit_rejected = true;
        }
        MDBXC_TEST_ASSERT(changes.empty());

        try {
            session->commit_to_outbox(outbox, make_node(0xDB), make_node(0xDB));
        } catch (const std::logic_error&) {
            retry_rejected = true;
        }
    }
    MDBXC_TEST_ASSERT(caught);
    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(retry_rejected);
    MDBXC_TEST_ASSERT(table.count() == 0u);
    MDBXC_TEST_ASSERT(
        engine.pending_logical_deliveries(
            make_node(0xDB), make_node(0xDB)).empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_capture_session_rolls_back_partial_erase() {
    const std::string path =
        "test_key_multi_value_logical_adapter_partial_erase.mdbx";
    const std::string dbi_name = "logical_key_multi_value_partial_erase";
    const std::string schema_id =
        "app.logical_key_multi_value_partial_erase.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    {
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(make_node(0x54), make_node(0xDB));
        engine.register_logical_schema(
            schema_id, make_key_multi_value_record(dbi_name));

        mdbxc::KeyMultiValueTable<int, std::string> table(conn, dbi_name);
        IntStringMultiAdapter adapter(table, schema_id);
        table.insert(9, "nine");

        {
            mdbxc::Transaction txn =
                conn->transaction(mdbxc::TransactionMode::WRITABLE);
            MDBX_dbi dbi = 0;
            MDBXC_TEST_ASSERT(
                mdbx_dbi_open(txn.handle(), dbi_name.c_str(),
                              MDBX_DUPSORT | mdbxc::get_mdbx_flags<int>(),
                              &dbi) == MDBX_SUCCESS);

            mdbxc::SerializeScratch key_scratch;
            MDBX_val key = mdbxc::serialize_key<
                mdbxc::DefaultTableOptions::safe_integer_key>(
                    9, key_scratch);
            std::uint8_t corrupt_value_byte = 0xFFu;
            MDBX_val corrupt_value = {&corrupt_value_byte, 1u};
            MDBXC_TEST_ASSERT(
                mdbx_put(txn.handle(), dbi, &key, &corrupt_value,
                         MDBX_UPSERT) == MDBX_SUCCESS);
            txn.commit();
        }

        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        bool caught = false;
        try {
            session->erase(9, "nine");
        } catch (const std::runtime_error&) {
            caught = true;
        }
        MDBXC_TEST_ASSERT(caught);
        MDBXC_TEST_ASSERT(session->pending_size() == 0u);

        std::vector<mdbxc::sync::LogicalChange> changes;
        bool commit_rejected = false;
        try {
            session->commit(changes);
        } catch (const std::logic_error&) {
            commit_rejected = true;
        }
        MDBXC_TEST_ASSERT(commit_rejected);
        MDBXC_TEST_ASSERT(changes.empty());
    }

    conn->disconnect();
    conn = mdbxc::Connection::create(cfg);
    mdbxc::KeyMultiValueTable<int, std::string> reopened_table(conn, dbi_name);
    MDBXC_TEST_ASSERT(reopened_table.count(9) == 2u);

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_logical_frame_replicates_capture_session() {
    const std::string source_path =
        "test_key_multi_value_logical_frame_source.mdbx";
    const std::string replica_path =
        "test_key_multi_value_logical_frame_replica.mdbx";
    const std::string dbi_name = "logical_key_multi_value_frame";
    const std::string schema_id = "app.logical_key_multi_value_frame.v1";
    cleanup(source_path);
    cleanup(replica_path);

    mdbxc::Config source_cfg;
    source_cfg.pathname = source_path;
    source_cfg.max_dbs = 16;
    source_cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> source =
        mdbxc::Connection::create(source_cfg);

    mdbxc::Config replica_cfg;
    replica_cfg.pathname = replica_path;
    replica_cfg.max_dbs = 16;
    replica_cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> replica =
        mdbxc::Connection::create(replica_cfg);

    mdbxc::sync::SyncEngine source_engine(source);
    source_engine.initialize_local_identity(make_node(0x51), make_node(0xD9));
    source_engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name));

    mdbxc::sync::SyncEngine replica_engine(replica);
    replica_engine.initialize_local_identity(make_node(0x52), make_node(0xD9));
    replica_engine.register_logical_schema(
        schema_id, make_key_multi_value_record(dbi_name));

    mdbxc::KeyMultiValueTable<int, std::string> source_table(source, dbi_name);
    mdbxc::KeyMultiValueTable<int, std::string> replica_table(replica, dbi_name);
    IntStringMultiAdapter source_adapter(source_table, schema_id);
    IntStringMultiAdapter replica_adapter(replica_table, schema_id);
    replica_engine.register_logical_adapter(replica_adapter);

    std::vector<mdbxc::sync::LogicalChange> captured;
    {
        std::unique_ptr<IntStringMultiAdapter::LogicalCaptureSession> session =
            source_adapter.begin_capture_session();
        session->insert(41, "forty-one");
        session->insert(41, "forty-one");
        session->insert(41, "other");
        MDBXC_TEST_ASSERT(session->erase(41, "forty-one") == 2u);
        session->commit(captured);
    }

    MDBXC_TEST_ASSERT(source_table.count(41, "forty-one") == 0u);
    MDBXC_TEST_ASSERT(source_table.count(41, "other") == 1u);

    mdbxc::sync::LogicalChangeFrame frame;
    frame.changes = captured;
    const std::vector<std::uint8_t> wire =
        mdbxc::sync::LogicalChangeFrameCodec::encode(frame);
    const mdbxc::sync::LogicalApplyResult result =
        replica_engine.apply_logical_frame_bytes(wire);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(replica_table.count(41, "forty-one") == 0u);
    MDBXC_TEST_ASSERT(replica_table.count(41, "other") == 1u);

    source->disconnect();
    replica->disconnect();
    cleanup(source_path);
    cleanup(replica_path);
}

void test_key_table_logical_capture_session_commits_typed_local_writes() {
    const std::string path =
        "test_key_table_logical_adapter_session.mdbx";
    const std::string dbi_name = "logical_key_table_session";
    const std::string schema_id = "app.logical_key_table_session.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x4A);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xD3));
    engine.register_logical_schema(
        schema_id, make_key_table_record(dbi_name));

    mdbxc::KeyTable<int> table(conn, dbi_name);
    IntKeyTableAdapter adapter(table, schema_id);
    mdbxc::sync::ThreadLocalChangeAccumulator raw_capture(conn);
    conn->attach_sync_capture(&raw_capture);

    std::vector<mdbxc::sync::LogicalChange> changes;
    {
        std::unique_ptr<IntKeyTableAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        MDBXC_TEST_ASSERT(session->insert(1));
        MDBXC_TEST_ASSERT(!session->insert(1));
        MDBXC_TEST_ASSERT(session->insert(2));
        MDBXC_TEST_ASSERT(session->erase(1));
        MDBXC_TEST_ASSERT(!session->erase(9));
        MDBXC_TEST_ASSERT(session->pending_size() == 3u);
        session->commit(changes);
    }
    conn->detach_sync_capture();

    MDBXC_TEST_ASSERT(changes.size() == 3u);
    MDBXC_TEST_ASSERT(changes[0].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyTableLogicalOpcode::Insert));
    MDBXC_TEST_ASSERT(changes[1].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyTableLogicalOpcode::Insert));
    MDBXC_TEST_ASSERT(changes[2].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyTableLogicalOpcode::Delete));
    MDBXC_TEST_ASSERT(!table.contains(1));
    MDBXC_TEST_ASSERT(table.contains(2));

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::ChangeLogStore changelog(conn->env_handle());
        changelog.open(txn.handle());
        MDBXC_TEST_ASSERT(!changelog.contains(txn.handle(), node, 1));
    }

    conn->disconnect();
    cleanup(path);
}

void test_key_table_logical_capture_session_rolls_back_when_outbox_fails() {
    const std::string path =
        "test_key_table_logical_adapter_session_outbox_failure.mdbx";
    const std::string dbi_name = "logical_key_table_session_outbox_failure";
    const std::string schema_id =
        "app.logical_key_table_session_outbox_failure.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x4D), make_node(0xD5));
    engine.register_logical_schema(
        schema_id, make_key_table_record(dbi_name));

    mdbxc::KeyTable<int> table(conn, dbi_name);
    IntKeyTableAdapter adapter(table, schema_id);
    ThrowingLogicalDeliveryOutbox outbox;
    bool caught = false;
    bool commit_rejected = false;
    bool retry_rejected = false;
    {
        std::unique_ptr<IntKeyTableAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        MDBXC_TEST_ASSERT(session->insert(8));
        try {
            session->commit_to_outbox(outbox, make_node(0xD6), make_node(0xD6));
        } catch (const std::runtime_error&) {
            caught = true;
        }
        MDBXC_TEST_ASSERT(session->pending_size() == 0u);

        std::vector<mdbxc::sync::LogicalChange> changes;
        try {
            session->commit(changes);
        } catch (const std::logic_error&) {
            commit_rejected = true;
        }
        MDBXC_TEST_ASSERT(changes.empty());

        try {
            session->commit_to_outbox(outbox, make_node(0xD6), make_node(0xD6));
        } catch (const std::logic_error&) {
            retry_rejected = true;
        }
    }
    MDBXC_TEST_ASSERT(caught);
    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(retry_rejected);
    MDBXC_TEST_ASSERT(!table.contains(8));
    MDBXC_TEST_ASSERT(
        engine.pending_logical_deliveries(
            make_node(0xD6), make_node(0xD6)).empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_table_logical_frame_replicates_capture_session() {
    const std::string source_path =
        "test_key_table_logical_frame_source.mdbx";
    const std::string replica_path =
        "test_key_table_logical_frame_replica.mdbx";
    const std::string dbi_name = "logical_key_table_frame";
    const std::string schema_id = "app.logical_key_table_frame.v1";
    cleanup(source_path);
    cleanup(replica_path);

    mdbxc::Config source_cfg;
    source_cfg.pathname = source_path;
    source_cfg.max_dbs = 16;
    source_cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> source =
        mdbxc::Connection::create(source_cfg);

    mdbxc::Config replica_cfg;
    replica_cfg.pathname = replica_path;
    replica_cfg.max_dbs = 16;
    replica_cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> replica =
        mdbxc::Connection::create(replica_cfg);

    mdbxc::sync::SyncEngine source_engine(source);
    source_engine.initialize_local_identity(make_node(0x4B),
                                            make_node(0xD4));
    source_engine.register_logical_schema(
        schema_id, make_key_table_record(dbi_name));

    mdbxc::sync::SyncEngine replica_engine(replica);
    replica_engine.initialize_local_identity(make_node(0x4C),
                                             make_node(0xD4));
    replica_engine.register_logical_schema(
        schema_id, make_key_table_record(dbi_name));

    mdbxc::KeyTable<int> source_table(source, dbi_name);
    mdbxc::KeyTable<int> replica_table(replica, dbi_name);
    IntKeyTableAdapter source_adapter(source_table, schema_id);
    IntKeyTableAdapter replica_adapter(replica_table, schema_id);
    replica_engine.register_logical_adapter(replica_adapter);

    std::vector<mdbxc::sync::LogicalChange> captured;
    {
        std::unique_ptr<IntKeyTableAdapter::LogicalCaptureSession> session =
            source_adapter.begin_capture_session();
        MDBXC_TEST_ASSERT(session->insert(41));
        MDBXC_TEST_ASSERT(session->insert(42));
        MDBXC_TEST_ASSERT(session->erase(42));
        session->commit(captured);
    }

    MDBXC_TEST_ASSERT(captured.size() == 3u);
    MDBXC_TEST_ASSERT(source_table.contains(41));
    MDBXC_TEST_ASSERT(!source_table.contains(42));

    mdbxc::sync::LogicalChangeFrame frame;
    frame.changes = captured;
    const std::vector<std::uint8_t> wire =
        mdbxc::sync::LogicalChangeFrameCodec::encode(frame);
    const mdbxc::sync::LogicalApplyResult result =
        replica_engine.apply_logical_frame_bytes(wire);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(replica_table.contains(41));
    MDBXC_TEST_ASSERT(!replica_table.contains(42));

    source->disconnect();
    replica->disconnect();
    cleanup(source_path);
    cleanup(replica_path);
}

void test_key_value_logical_adapter_engine_rejects_unknown_schema() {
    const std::string path = "test_key_value_logical_adapter_unknown.mdbx";
    const std::string dbi_name = "logical_key_value_unknown";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x17), make_node(0xA7));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_unknown.v1");

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_upsert(5, "five"));

    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("No logical adapter") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(5));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_engine_rejects_missing_schema_marker() {
    const std::string path = "test_key_value_logical_adapter_missing_marker.mdbx";
    const std::string dbi_name = "logical_key_value_missing_marker";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x1A), make_node(0xAA));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_missing_marker.v1");
    engine.register_logical_adapter(adapter);

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_upsert(6, "six"));
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("schema marker") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(6));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_engine_rejects_stale_schema_marker() {
    const std::string path = "test_key_value_logical_adapter_stale_marker.mdbx";
    const std::string dbi_name = "logical_key_value_stale_marker";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x1B), make_node(0xAB));
    engine.register_logical_schema("app.logical_kv_stale_marker.v1",
                                   make_record(dbi_name, 1));
    engine.migrate_logical_schema("app.logical_kv_stale_marker.v1",
                                  make_record(dbi_name, 1),
                                  make_record(dbi_name, 2));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_stale_marker.v1", 1);
    engine.register_logical_adapter(adapter);

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_upsert(7, "seven"));
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("schema marker") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(7));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_engine_rejects_marker_dbi_mismatch() {
    const std::string path = "test_key_value_logical_adapter_dbi_marker.mdbx";
    const std::string dbi_name = "logical_key_value_dbi_marker";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x1C), make_node(0xAC));
    engine.register_logical_schema("app.logical_kv_dbi_marker.v1",
                                   make_record(dbi_name + "_other"));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_dbi_marker.v1");
    engine.register_logical_adapter(adapter);

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_upsert(8, "eight"));
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("DBI set") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(8));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_engine_accepts_multi_dbi_adapter_with_primary_contract() {
    const std::string path = "test_key_value_logical_adapter_multi_dbi.mdbx";
    const std::string dbi_name = "logical_key_value_multi_dbi";
    const std::string secondary_dbi_name = dbi_name + "_index";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x1E), make_node(0xAE));
    mdbxc::sync::LogicalSchemaRecord record = make_record(dbi_name);
    record.dbi_names.push_back(secondary_dbi_name);
    engine.register_logical_schema("app.logical_kv_multi_dbi.v1", record);

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    MultiDbiLogicalAdapter adapter(
        table, secondary_dbi_name, "app.logical_kv_multi_dbi.v1");
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalChange change;
    change.schema = adapter.schema_ref();
    change.opcode = mdbxc::sync::opcode_value(
        mdbxc::sync::KeyValueTableLogicalOpcode::Upsert);
    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(change);
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    const std::pair<bool, std::string> found = table.find_compat(31);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "thirty-one");

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_engine_rejects_multi_dbi_primary_mismatch() {
    const std::string path =
        "test_key_value_logical_adapter_multi_dbi_primary.mdbx";
    const std::string dbi_name = "logical_key_value_multi_dbi_primary";
    const std::string secondary_dbi_name = dbi_name + "_index";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x1F), make_node(0xAF));
    mdbxc::sync::LogicalSchemaRecord record = make_record(dbi_name);
    record.dbi_name = secondary_dbi_name;
    record.dbi_names.push_back(secondary_dbi_name);
    engine.register_logical_schema(
        "app.logical_kv_multi_dbi_primary.v1", record);

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    MultiDbiLogicalAdapter adapter(
        table, secondary_dbi_name,
        "app.logical_kv_multi_dbi_primary.v1");
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalChange change;
    change.schema = adapter.schema_ref();
    change.opcode = mdbxc::sync::opcode_value(
        mdbxc::sync::KeyValueTableLogicalOpcode::Upsert);
    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(change);
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("primary DBI") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(31));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_engine_accepts_legacy_single_dbi_default_primary() {
    const std::string path =
        "test_key_value_logical_adapter_legacy_single.mdbx";
    const std::string dbi_name = "logical_key_value_legacy_single";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x20), make_node(0xB0));
    engine.register_logical_schema("app.logical_kv_legacy_single.v1",
                                   make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    LegacySingleDbiLogicalAdapter adapter(
        table, "app.logical_kv_legacy_single.v1");
    engine.register_logical_adapter(adapter);
    MDBXC_TEST_ASSERT(adapter.primary_dbi() == dbi_name);

    mdbxc::sync::LogicalChange change;
    change.schema = adapter.schema_ref();
    change.opcode = mdbxc::sync::opcode_value(
        mdbxc::sync::KeyValueTableLogicalOpcode::Upsert);
    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(change);
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(result.ok);
    const std::pair<bool, std::string> found = table.find_compat(32);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "thirty-two");

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_engine_rejects_legacy_multi_dbi_without_primary() {
    const std::string path =
        "test_key_value_logical_adapter_legacy_multi.mdbx";
    const std::string dbi_name = "logical_key_value_legacy_multi";
    const std::string secondary_dbi_name = dbi_name + "_index";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x21), make_node(0xB1));
    mdbxc::sync::LogicalSchemaRecord record = make_record(dbi_name);
    record.dbi_names.push_back(secondary_dbi_name);
    engine.register_logical_schema("app.logical_kv_legacy_multi.v1",
                                   record);

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    LegacyMultiDbiLogicalAdapter adapter(
        table, secondary_dbi_name, "app.logical_kv_legacy_multi.v1");
    engine.register_logical_adapter(adapter);
    MDBXC_TEST_ASSERT(adapter.primary_dbi().empty());

    mdbxc::sync::LogicalChange change;
    change.schema = adapter.schema_ref();
    change.opcode = mdbxc::sync::opcode_value(
        mdbxc::sync::KeyValueTableLogicalOpcode::Upsert);
    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(change);
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("primary DBI") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(32));

    conn->disconnect();
    cleanup(path);
}

void run_primary_contract_rejection(
        const std::string& suffix,
        const std::string& primary_dbi,
        const std::vector<std::string>& affected_dbis,
        const mdbxc::sync::LogicalSchemaRecord& record,
        const std::string& expected_error) {
    const std::string path =
        "test_key_value_logical_adapter_primary_" + suffix + ".mdbx";
    const std::string dbi_name =
        "logical_key_value_primary_" + suffix;
    const std::string schema_id =
        "app.logical_kv_primary_" + suffix + ".v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x22), make_node(0xB2));
    engine.register_logical_schema(schema_id, record);

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    ConfigurablePrimaryLogicalAdapter adapter(
        table, schema_id, primary_dbi, affected_dbis);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalChange change;
    change.schema = adapter.schema_ref();
    change.opcode = mdbxc::sync::opcode_value(
        mdbxc::sync::KeyValueTableLogicalOpcode::Upsert);
    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(change);
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find(expected_error) !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(33));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_engine_rejects_explicit_empty_primary() {
    const std::string suffix = "empty_primary";
    const std::string dbi_name =
        "logical_key_value_primary_" + suffix;
    std::vector<std::string> affected_dbis;
    affected_dbis.push_back(dbi_name);
    run_primary_contract_rejection(
        suffix, std::string(), affected_dbis, make_record(dbi_name),
        "primary DBI is empty");
}

void test_key_value_logical_engine_rejects_primary_missing_from_affected() {
    const std::string suffix = "missing_primary";
    const std::string dbi_name =
        "logical_key_value_primary_" + suffix;
    const std::string secondary_dbi_name = dbi_name + "_index";
    std::vector<std::string> affected_dbis;
    affected_dbis.push_back(dbi_name);
    affected_dbis.push_back(secondary_dbi_name);
    mdbxc::sync::LogicalSchemaRecord record = make_record(dbi_name);
    record.dbi_names.push_back(secondary_dbi_name);
    run_primary_contract_rejection(
        suffix, dbi_name + "_missing", affected_dbis, record,
        "not listed");
}

void test_key_value_logical_engine_rejects_duplicate_affected_dbis() {
    const std::string suffix = "duplicate_affected";
    const std::string dbi_name =
        "logical_key_value_primary_" + suffix;
    std::vector<std::string> affected_dbis;
    affected_dbis.push_back(dbi_name);
    affected_dbis.push_back(dbi_name);
    run_primary_contract_rejection(
        suffix, dbi_name, affected_dbis, make_record(dbi_name),
        "DBI set");
}

void test_key_value_logical_engine_suppresses_generic_raw_capture() {
    const std::string path = "test_key_value_logical_adapter_engine_capture.mdbx";
    const std::string dbi_name = "logical_key_value_engine_capture";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x1D);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xAD));
    engine.register_logical_schema("app.logical_kv_engine_capture.v1",
                                   make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    RawWritingLogicalAdapter adapter(
        table, "app.logical_kv_engine_capture.v1");
    engine.register_logical_adapter(adapter);

    mdbxc::sync::ThreadLocalChangeAccumulator capture(conn);
    conn->attach_sync_capture(&capture);

    std::vector<mdbxc::sync::LogicalChange> changes;
    mdbxc::sync::LogicalChange change;
    change.schema = adapter.schema_ref();
    change.opcode = mdbxc::sync::opcode_value(
        mdbxc::sync::KeyValueTableLogicalOpcode::Upsert);
    changes.push_back(change);
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_changes(changes);
    conn->detach_sync_capture();
    MDBXC_TEST_ASSERT(result.ok);

    const std::pair<bool, std::string> found = table.find_compat(30);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "thirty");

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::ChangeLogStore changelog(conn->env_handle());
        changelog.open(txn.handle());
        MDBXC_TEST_ASSERT(!changelog.contains(txn.handle(), node, 1));
    }

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_capture_session_commits_typed_local_writes() {
    const std::string source_path =
        "test_key_value_logical_adapter_session_source.mdbx";
    const std::string replica_path =
        "test_key_value_logical_adapter_session_replica.mdbx";
    const std::string dbi_name = "logical_key_value_session";
    cleanup(source_path);
    cleanup(replica_path);

    mdbxc::Config source_cfg;
    source_cfg.pathname = source_path;
    source_cfg.max_dbs = 16;
    source_cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> source =
        mdbxc::Connection::create(source_cfg);

    mdbxc::sync::SyncEngine source_engine(source);
    const mdbxc::sync::NodeId source_node = make_node(0x1E);
    source_engine.initialize_local_identity(source_node, make_node(0xAE));
    source_engine.register_logical_schema("app.logical_kv_session.v1",
                                          make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> source_table(source, dbi_name);
    IntStringAdapter source_adapter(
        source_table, "app.logical_kv_session.v1");
    mdbxc::sync::ThreadLocalChangeAccumulator raw_capture(source);
    source->attach_sync_capture(&raw_capture);

    std::vector<mdbxc::sync::LogicalChange> changes;
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            source_adapter.begin_capture_session();
        session->insert_or_assign(1, "one");
        session->insert_or_assign(2, "two");
        const bool removed = session->erase(1);
        MDBXC_TEST_ASSERT(removed);
        const bool missing = session->erase(9);
        MDBXC_TEST_ASSERT(!missing);
        MDBXC_TEST_ASSERT(session->pending_size() == 3u);
        session->commit(changes);
    }
    source->detach_sync_capture();

    MDBXC_TEST_ASSERT(changes.size() == 3u);
    MDBXC_TEST_ASSERT(changes[0].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyValueTableLogicalOpcode::Upsert));
    MDBXC_TEST_ASSERT(changes[1].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyValueTableLogicalOpcode::Upsert));
    MDBXC_TEST_ASSERT(changes[2].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyValueTableLogicalOpcode::Delete));
    MDBXC_TEST_ASSERT(!source_table.contains(1));
    const std::pair<bool, std::string> source_found =
        source_table.find_compat(2);
    MDBXC_TEST_ASSERT(source_found.first);
    MDBXC_TEST_ASSERT(source_found.second == "two");

    {
        mdbxc::Transaction txn =
            source->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::ChangeLogStore changelog(source->env_handle());
        changelog.open(txn.handle());
        MDBXC_TEST_ASSERT(!changelog.contains(txn.handle(), source_node, 1));
    }

    mdbxc::Config replica_cfg;
    replica_cfg.pathname = replica_path;
    replica_cfg.max_dbs = 16;
    replica_cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> replica =
        mdbxc::Connection::create(replica_cfg);

    mdbxc::sync::SyncEngine replica_engine(replica);
    replica_engine.initialize_local_identity(make_node(0x1F), make_node(0xAE));
    replica_engine.register_logical_schema("app.logical_kv_session.v1",
                                           make_record(dbi_name));
    mdbxc::KeyValueTable<int, std::string> replica_table(replica, dbi_name);
    IntStringAdapter replica_adapter(
        replica_table, "app.logical_kv_session.v1");
    replica_engine.register_logical_adapter(replica_adapter);

    const mdbxc::sync::LogicalApplyResult applied =
        replica_engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(applied.ok);
    MDBXC_TEST_ASSERT(!replica_table.contains(1));
    const std::pair<bool, std::string> replica_found =
        replica_table.find_compat(2);
    MDBXC_TEST_ASSERT(replica_found.first);
    MDBXC_TEST_ASSERT(replica_found.second == "two");

    source->disconnect();
    replica->disconnect();
    cleanup(source_path);
    cleanup(replica_path);
}

void test_key_value_logical_capture_session_commits_to_outbox_atomically() {
    const std::string path =
        "test_key_value_logical_adapter_session_outbox.mdbx";
    const std::string dbi_name = "logical_key_value_session_outbox";
    const std::string schema_id = "app.logical_kv_session_outbox.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x69);
    const mdbxc::sync::DbId destination = make_node(0xD9);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0xC9));
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, schema_id);
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->insert_or_assign(7, "seven");
        const mdbxc::sync::LogicalDeliveryEnvelope envelope =
            session->commit_to_outbox(engine, destination, destination);
        MDBXC_TEST_ASSERT(envelope.destination_db_uuid == destination);
        MDBXC_TEST_ASSERT(envelope.origin_node_id == node);
        MDBXC_TEST_ASSERT(envelope.origin_sequence == 1u);
    }

    const std::pair<bool, std::string> found = table.find_compat(7);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "seven");
    const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending =
        engine.pending_logical_deliveries(destination, destination);
    MDBXC_TEST_ASSERT(pending.size() == 1u);
    MDBXC_TEST_ASSERT(pending[0].frame.changes.size() == 1u);
    MDBXC_TEST_ASSERT(pending[0].frame.changes[0].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyValueTableLogicalOpcode::Upsert));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_capture_session_rolls_back_when_outbox_fails() {
    const std::string path =
        "test_key_value_logical_adapter_session_outbox_failure.mdbx";
    const std::string dbi_name = "logical_key_value_session_outbox_failure";
    const std::string schema_id = "app.logical_kv_session_outbox_failure.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x6A), make_node(0xCA));
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, schema_id);
    ThrowingLogicalDeliveryOutbox outbox;
    bool caught = false;
    bool commit_rejected = false;
    bool retry_rejected = false;
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->insert_or_assign(8, "eight");
        try {
            session->commit_to_outbox(outbox, make_node(0xDA), make_node(0xDA));
        } catch (const std::runtime_error&) {
            caught = true;
        }
        MDBXC_TEST_ASSERT(session->pending_size() == 0u);

        std::vector<mdbxc::sync::LogicalChange> changes;
        try {
            session->commit(changes);
        } catch (const std::logic_error&) {
            commit_rejected = true;
        }
        MDBXC_TEST_ASSERT(changes.empty());

        try {
            session->commit_to_outbox(outbox, make_node(0xDA), make_node(0xDA));
        } catch (const std::logic_error&) {
            retry_rejected = true;
        }
    }
    MDBXC_TEST_ASSERT(caught);
    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(retry_rejected);
    MDBXC_TEST_ASSERT(!table.contains(8));
    MDBXC_TEST_ASSERT(
        engine.pending_logical_deliveries(
            make_node(0xDA), make_node(0xDA)).empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_frame_replicates_capture_session() {
    const std::string source_path =
        "test_key_value_logical_frame_source.mdbx";
    const std::string replica_path =
        "test_key_value_logical_frame_replica.mdbx";
    const std::string dbi_name = "logical_key_value_frame";
    const std::string schema_id = "app.logical_kv_frame.v1";
    cleanup(source_path);
    cleanup(replica_path);

    mdbxc::Config source_cfg;
    source_cfg.pathname = source_path;
    source_cfg.max_dbs = 16;
    source_cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> source =
        mdbxc::Connection::create(source_cfg);

    mdbxc::Config replica_cfg;
    replica_cfg.pathname = replica_path;
    replica_cfg.max_dbs = 16;
    replica_cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> replica =
        mdbxc::Connection::create(replica_cfg);

    mdbxc::sync::SyncEngine source_engine(source);
    source_engine.initialize_local_identity(make_node(0x32),
                                            make_node(0xC2));
    source_engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::sync::SyncEngine replica_engine(replica);
    replica_engine.initialize_local_identity(make_node(0x33),
                                             make_node(0xC2));
    replica_engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> source_table(source, dbi_name);
    mdbxc::KeyValueTable<int, std::string> replica_table(replica, dbi_name);
    IntStringAdapter source_adapter(source_table, schema_id);
    IntStringAdapter replica_adapter(replica_table, schema_id);
    replica_engine.register_logical_adapter(replica_adapter);

    std::vector<mdbxc::sync::LogicalChange> captured;
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            source_adapter.begin_capture_session();
        session->insert_or_assign(41, "forty-one");
        session->insert_or_assign(42, "forty-two");
        MDBXC_TEST_ASSERT(session->erase(42));
        session->commit(captured);
    }

    MDBXC_TEST_ASSERT(captured.size() == 3u);
    MDBXC_TEST_ASSERT(source_table.contains(41));
    MDBXC_TEST_ASSERT(!source_table.contains(42));

    mdbxc::sync::LogicalChangeFrame frame;
    frame.changes = captured;
    const std::vector<std::uint8_t> wire =
        mdbxc::sync::LogicalChangeFrameCodec::encode(frame);
    const mdbxc::sync::LogicalApplyResult result =
        replica_engine.apply_logical_frame_bytes(wire);
    MDBXC_TEST_ASSERT(result.ok);

    const std::pair<bool, std::string> found =
        replica_table.find_compat(41);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "forty-one");
    MDBXC_TEST_ASSERT(!replica_table.contains(42));

    source->disconnect();
    replica->disconnect();
    cleanup(source_path);
    cleanup(replica_path);
}

void test_key_value_logical_frame_rejects_malformed_bytes_before_apply() {
    const std::string path =
        "test_key_value_logical_frame_malformed.mdbx";
    const std::string dbi_name = "logical_key_value_frame_malformed";
    const std::string schema_id = "app.logical_kv_frame_malformed.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x34), make_node(0xC4));
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, schema_id);
    engine.register_logical_adapter(adapter);

    std::vector<std::uint8_t> malformed;
    malformed.push_back(0);
    malformed.push_back(1);
    malformed.push_back(2);
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_frame_bytes(malformed);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("decode failed") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(table.count() == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_frame_reports_apply_stage_exception() {
    const std::string path =
        "test_key_value_logical_frame_apply_exception.mdbx";
    const std::string dbi_name = "logical_key_value_frame_apply_exception";
    const std::string schema_id =
        "app.logical_kv_frame_apply_exception.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x35), make_node(0xC5));
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    ThrowingPreflightLogicalAdapter adapter(table, schema_id);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalChangeFrame frame;
    std::vector<std::uint8_t> payload;
    frame.changes.push_back(mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, payload));
    const std::vector<std::uint8_t> encoded =
        mdbxc::sync::LogicalChangeFrameCodec::encode(frame);

    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_frame_bytes(encoded);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("apply failed") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(result.error.find("decode failed") ==
                      std::string::npos);
    MDBXC_TEST_ASSERT(!table.contains(88));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_envelope_deduplicates_after_reopen() {
    const std::string path =
        "test_key_value_logical_delivery_dedup.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_dedup";
    const std::string schema_id = "app.logical_kv_delivery_dedup.v1";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x36);
    const mdbxc::sync::NodeId origin_node = make_node(0x37);
    const mdbxc::sync::NodeId db_uuid = make_node(0xC6);

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = origin_node;
    envelope.origin_sequence = 1;
    envelope.frame_id = "frame-0001";
    {
        mdbxc::sync::LogicalSchemaRef ref;
        ref.schema_id = schema_id;
        ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
        ref.schema_version = 1;
        std::vector<std::uint8_t> payload;
        envelope.frame.changes.push_back(
            mdbxc::sync::LogicalChange(ref, 1u, 0u, payload));
    }
    const std::vector<std::uint8_t> encoded =
        mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(envelope);

    {
        mdbxc::Config cfg;
        cfg.pathname = path;
        cfg.max_dbs = 16;
        cfg.no_subdir = true;
        std::shared_ptr<mdbxc::Connection> conn =
            mdbxc::Connection::create(cfg);

        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, db_uuid);
        engine.register_logical_schema(schema_id, make_record(dbi_name));

        mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
        int apply_calls = 0;
        CountingDeliveryLogicalAdapter adapter(
            table, schema_id, apply_calls);
        engine.register_logical_adapter(adapter);

        const mdbxc::sync::LogicalApplyResult first =
            engine.apply_logical_delivery_envelope_bytes(encoded);
        MDBXC_TEST_ASSERT(first.ok);
        MDBXC_TEST_ASSERT(apply_calls == 1);
        const std::pair<bool, std::string> found = table.find_compat(90);
        MDBXC_TEST_ASSERT(found.first);
        MDBXC_TEST_ASSERT(found.second == "1");

        conn->disconnect();
    }

    {
        mdbxc::Config cfg;
        cfg.pathname = path;
        cfg.max_dbs = 16;
        cfg.no_subdir = true;
        std::shared_ptr<mdbxc::Connection> conn =
            mdbxc::Connection::create(cfg);

        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, db_uuid);
        engine.register_logical_schema(schema_id, make_record(dbi_name));

        mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
        int apply_calls = 0;
        bool affected_should_fail = true;
        int affected_calls = 0;
        CountingDeliveryLogicalAdapter adapter(
            table, schema_id, apply_calls, nullptr,
            &affected_should_fail, &affected_calls);
        engine.register_logical_adapter(adapter);

        const mdbxc::sync::LogicalApplyResult duplicate =
            engine.apply_logical_delivery_envelope_bytes(encoded);
        MDBXC_TEST_ASSERT(duplicate.ok);
        MDBXC_TEST_ASSERT(apply_calls == 0);
        MDBXC_TEST_ASSERT(affected_calls == 0);
        const std::pair<bool, std::string> found = table.find_compat(90);
        MDBXC_TEST_ASSERT(found.first);
        MDBXC_TEST_ASSERT(found.second == "1");

        conn->disconnect();
    }

    cleanup(path);
}

void test_key_value_logical_delivery_envelope_rejects_wrong_destination() {
    const std::string path =
        "test_key_value_logical_delivery_wrong_destination.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_wrong_dest";
    const std::string schema_id = "app.logical_kv_delivery_wrong_dest.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId db_uuid = make_node(0xC7);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x38), db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    bool affected_should_fail = true;
    int affected_calls = 0;
    CountingDeliveryLogicalAdapter adapter(
        table, schema_id, apply_calls, nullptr,
        &affected_should_fail, &affected_calls);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = make_node(0xC8);
    envelope.origin_node_id = make_node(0x39);
    envelope.origin_sequence = 1;
    envelope.frame_id = "wrong-destination";
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, std::vector<std::uint8_t>()));

    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_delivery_envelope(envelope);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find("destination") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(apply_calls == 0);
    MDBXC_TEST_ASSERT(affected_calls == 0);
    MDBXC_TEST_ASSERT(!table.contains(90));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_envelope_rejects_identity_collision() {
    const std::string path =
        "test_key_value_logical_delivery_identity_collision.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_collision";
    const std::string schema_id = "app.logical_kv_delivery_collision.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId db_uuid = make_node(0xC9);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x3A), db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    bool affected_should_fail = false;
    int affected_calls = 0;
    CountingDeliveryLogicalAdapter adapter(
        table, schema_id, apply_calls, nullptr,
        &affected_should_fail, &affected_calls);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = make_node(0x3B);
    envelope.origin_sequence = 7;
    envelope.frame_id = "identity-collision";
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, std::vector<std::uint8_t>()));

    const mdbxc::sync::LogicalApplyResult first =
        engine.apply_logical_delivery_envelope_bytes(
            mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(envelope));
    MDBXC_TEST_ASSERT(first.ok);
    MDBXC_TEST_ASSERT(apply_calls == 1);
    std::pair<bool, std::string> found = table.find_compat(90);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "1");

    mdbxc::sync::LogicalDeliveryEnvelope collision = envelope;
    std::vector<std::uint8_t> payload;
    payload.push_back(0x42u);
    collision.frame.changes[0] = mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, payload);
    affected_should_fail = true;

    const mdbxc::sync::LogicalApplyResult second =
        engine.apply_logical_delivery_envelope_bytes(
            mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(collision));
    MDBXC_TEST_ASSERT(!second.ok);
    MDBXC_TEST_ASSERT(second.error.find("identity conflict") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(apply_calls == 1);
    found = table.find_compat(90);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "1");

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_marker_rolls_back_after_apply_failure() {
    const std::string path =
        "test_key_value_logical_delivery_marker_rollback.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_rollback";
    const std::string schema_id = "app.logical_kv_delivery_rollback.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId db_uuid = make_node(0xCA);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x3C), db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    bool fail_preflight = true;
    CountingDeliveryLogicalAdapter adapter(
        table, schema_id, apply_calls, &fail_preflight);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = make_node(0x3D);
    envelope.origin_sequence = 8;
    envelope.frame_id = "marker-rollback";
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, std::vector<std::uint8_t>()));
    const std::vector<std::uint8_t> encoded =
        mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(envelope);

    const mdbxc::sync::LogicalApplyResult failed =
        engine.apply_logical_delivery_envelope_bytes(encoded);
    MDBXC_TEST_ASSERT(!failed.ok);
    MDBXC_TEST_ASSERT(failed.error.find(
                          "forced logical delivery preflight failure") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(apply_calls == 0);
    MDBXC_TEST_ASSERT(!table.contains(90));

    fail_preflight = false;
    const mdbxc::sync::LogicalApplyResult retried =
        engine.apply_logical_delivery_envelope_bytes(encoded);
    MDBXC_TEST_ASSERT(retried.ok);
    MDBXC_TEST_ASSERT(apply_calls == 1);
    const std::pair<bool, std::string> found = table.find_compat(90);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "1");

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_envelope_skips_self_origin() {
    const std::string path =
        "test_key_value_logical_delivery_self_origin.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_self_origin";
    const std::string schema_id = "app.logical_kv_delivery_self_origin.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId local_node = make_node(0x3E);
    const mdbxc::sync::NodeId db_uuid = make_node(0xCB);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    bool affected_should_fail = true;
    int affected_calls = 0;
    CountingDeliveryLogicalAdapter adapter(
        table, schema_id, apply_calls, nullptr,
        &affected_should_fail, &affected_calls);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = local_node;
    envelope.origin_sequence = 9;
    envelope.frame_id = "self-origin";
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, std::vector<std::uint8_t>()));

    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_delivery_envelope_bytes(
            mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(envelope));
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(apply_calls == 0);
    MDBXC_TEST_ASSERT(affected_calls == 0);
    MDBXC_TEST_ASSERT(!table.contains(90));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_prunes_markers_behind_watermark() {
    const std::string path =
        "test_key_value_logical_delivery_prune.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_prune";
    const std::string schema_id = "app.logical_kv_delivery_prune.v1";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x4D);
    const mdbxc::sync::NodeId origin_node = make_node(0x4E);
    const mdbxc::sync::NodeId other_origin_node = make_node(0x4F);
    const mdbxc::sync::NodeId db_uuid = make_node(0xD5);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;

    mdbxc::sync::LogicalDeliveryEnvelope first;
    first.destination_db_uuid = db_uuid;
    first.origin_node_id = origin_node;
    first.origin_sequence = 1;
    first.frame_id = "delivery-prune-1";

    mdbxc::sync::LogicalDeliveryEnvelope second;
    second.destination_db_uuid = db_uuid;
    second.origin_node_id = origin_node;
    second.origin_sequence = 2;
    second.frame_id = "delivery-prune-2";

    mdbxc::sync::LogicalDeliveryEnvelope third;
    third.destination_db_uuid = db_uuid;
    third.origin_node_id = origin_node;
    third.origin_sequence = 3;
    third.frame_id = "delivery-prune-3";

    mdbxc::sync::LogicalDeliveryEnvelope other_origin;
    other_origin.destination_db_uuid = db_uuid;
    other_origin.origin_node_id = other_origin_node;
    other_origin.origin_sequence = 1;
    other_origin.frame_id = "delivery-prune-other-origin";

    {
        std::shared_ptr<mdbxc::Connection> conn =
            mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, db_uuid);
        engine.register_logical_schema(schema_id, make_record(dbi_name));

        mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
        IntStringAdapter adapter(table, schema_id);
        engine.register_logical_adapter(adapter);

        first.frame.changes.push_back(adapter.make_upsert(90, "one"));
        second.frame.changes.push_back(adapter.make_upsert(90, "two"));
        third.frame.changes.push_back(adapter.make_upsert(90, "three"));
        other_origin.frame.changes.push_back(
            adapter.make_upsert(91, "other-origin"));

        MDBXC_TEST_ASSERT(
            engine.apply_logical_delivery_envelope(first).ok);
        MDBXC_TEST_ASSERT(
            engine.apply_logical_delivery_envelope(second).ok);
        MDBXC_TEST_ASSERT(
            engine.apply_logical_delivery_envelope(other_origin).ok);
        MDBXC_TEST_ASSERT(table.find_compat(90).second == "two");

        MDBXC_TEST_ASSERT(
            engine.prune_logical_delivery_markers(origin_node, 1) == 1u);
        MDBXC_TEST_ASSERT(
            engine.prune_logical_delivery_markers(origin_node, 1) == 0u);

        MDBXC_TEST_ASSERT(
            engine.apply_logical_delivery_envelope(first).ok);
        MDBXC_TEST_ASSERT(table.find_compat(90).second == "two");
        MDBXC_TEST_ASSERT(
            engine.apply_logical_delivery_envelope(third).ok);
        MDBXC_TEST_ASSERT(table.find_compat(90).second == "three");
        MDBXC_TEST_ASSERT(table.find_compat(91).second == "other-origin");

        {
            mdbxc::Transaction txn =
                conn->transaction(mdbxc::TransactionMode::READ_ONLY);
            mdbxc::sync::LogicalDeliveryStore delivery(conn->env_handle());
            delivery.open(txn.handle());
            MDBXC_TEST_ASSERT(
                delivery.watermark(txn.handle(), origin_node) == 1u);
            MDBXC_TEST_ASSERT(delivery.count(txn.handle()) == 3u);
            MDBXC_TEST_ASSERT(!delivery.contains(txn.handle(), first));
            MDBXC_TEST_ASSERT(delivery.contains(txn.handle(), second));
        }

        MDBXC_TEST_ASSERT(
            engine.prune_logical_delivery_markers(origin_node, 3) == 2u);
        bool decreasing_threw = false;
        try {
            (void)engine.prune_logical_delivery_markers(origin_node, 2);
        } catch (const std::invalid_argument&) {
            decreasing_threw = true;
        }
        MDBXC_TEST_ASSERT(decreasing_threw);

        conn->disconnect();
    }

    {
        std::shared_ptr<mdbxc::Connection> conn =
            mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, db_uuid);
        engine.register_logical_schema(schema_id, make_record(dbi_name));

        mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
        IntStringAdapter adapter(table, schema_id);
        engine.register_logical_adapter(adapter);

        MDBXC_TEST_ASSERT(
            engine.apply_logical_delivery_envelope(first).ok);
        MDBXC_TEST_ASSERT(table.find_compat(90).second == "three");

        conn->disconnect();
    }

    cleanup(path);
}

void test_logical_delivery_store_reads_legacy_layout_without_watermarks() {
    const std::string path =
        "test_logical_delivery_legacy_without_watermarks.mdbx";
    const std::string dbi_name = "logical_delivery_legacy_table";
    const std::string schema_id = "app.logical_delivery_legacy.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId local_node = make_node(0x50);
    const mdbxc::sync::NodeId origin_node = make_node(0x51);
    const mdbxc::sync::NodeId db_uuid = make_node(0xD6);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, schema_id);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = origin_node;
    envelope.origin_sequence = 1;
    envelope.frame_id = "legacy-layout-marker";
    envelope.frame.changes.push_back(adapter.make_upsert(92, "legacy"));
    MDBXC_TEST_ASSERT(engine.apply_logical_delivery_envelope(envelope).ok);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        MDBX_dbi watermark_dbi = 0;
        const int open_rc = mdbx_dbi_open(
            txn.handle(), "_mdbxc_logical_delivery_watermarks",
            static_cast<MDBX_db_flags_t>(0), &watermark_dbi);
        if (open_rc == MDBX_SUCCESS) {
            mdbxc::check_mdbx(mdbx_drop(txn.handle(), watermark_dbi, 1),
                              "test legacy watermark DBI drop failed");
        } else {
            MDBXC_TEST_ASSERT(open_rc == MDBX_NOTFOUND);
        }
        txn.commit();
    }

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::LogicalDeliveryStore delivery(conn->env_handle());
        MDBXC_TEST_ASSERT(delivery.count(txn.handle()) == 1u);
        MDBXC_TEST_ASSERT(delivery.list_markers(txn.handle()).size() == 1u);
        MDBXC_TEST_ASSERT(
            delivery.watermark(txn.handle(), origin_node) == 0u);
        MDBXC_TEST_ASSERT(delivery.contains(txn.handle(), envelope));
    }

    conn->disconnect();
    cleanup(path);
}

void test_logical_delivery_store_reopens_watermark_after_aborted_create() {
    const std::string path =
        "test_logical_delivery_watermark_abort_reopen.mdbx";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId origin = make_node(0x52);
    mdbxc::sync::LogicalDeliveryStore store(conn->env_handle());

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        MDBXC_TEST_ASSERT(store.prune_up_to(txn.handle(), origin, 7u) == 0u);
        txn.rollback();
    }

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(store.watermark(txn.handle(), origin) == 0u);
    }

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        MDBXC_TEST_ASSERT(store.prune_up_to(txn.handle(), origin, 7u) == 0u);
        txn.commit();
    }

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(store.watermark(txn.handle(), origin) == 7u);
    }

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_envelope_accepts_long_frame_id() {
    const std::string path =
        "test_key_value_logical_delivery_long_frame_id.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_long_frame";
    const std::string schema_id = "app.logical_kv_delivery_long_frame.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId db_uuid = make_node(0xCC);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x3F), db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    CountingDeliveryLogicalAdapter adapter(table, schema_id, apply_calls);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = make_node(0x40);
    envelope.origin_sequence = 10;
    envelope.frame_id = std::string(3000u, 'f');
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, std::vector<std::uint8_t>()));

    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_delivery_envelope_bytes(
            mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(envelope));
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(apply_calls == 1);
    const std::pair<bool, std::string> found = table.find_compat(90);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "1");

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_envelope_keeps_custom_bounds() {
    const std::string path =
        "test_key_value_logical_delivery_custom_bounds.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_bounds";
    const std::string schema_id = "app.logical_kv_delivery_bounds.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId db_uuid = make_node(0xCD);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x41), db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    int apply_calls = 0;
    CountingOnlyDeliveryLogicalAdapter adapter(
        dbi_name, schema_id, apply_calls);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::CodecBounds bounds;
    bounds.max_ops_per_batch = 10001u;

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = make_node(0x42);
    envelope.origin_sequence = 11;
    envelope.frame_id = "custom-bounds";
    const mdbxc::sync::LogicalSchemaRef schema = adapter.schema_ref();
    envelope.frame.changes.reserve(bounds.max_ops_per_batch);
    for (std::uint32_t i = 0; i < bounds.max_ops_per_batch; ++i) {
        (void)i;
        envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
            schema, 1u, 0u, std::vector<std::uint8_t>()));
    }

    const std::vector<std::uint8_t> encoded =
        mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(
            envelope, &bounds);
    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_delivery_envelope_bytes(encoded, &bounds);
    MDBXC_TEST_ASSERT(result.ok);
    MDBXC_TEST_ASSERT(apply_calls ==
                      static_cast<int>(bounds.max_ops_per_batch));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_object_api_rejects_frame_id_bound() {
    const std::string path =
        "test_key_value_logical_delivery_object_bound.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_object_bound";
    const std::string schema_id = "app.logical_kv_delivery_object_bound.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId db_uuid = make_node(0xCE);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x43), db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    bool affected_should_fail = true;
    int affected_calls = 0;
    CountingDeliveryLogicalAdapter adapter(
        table, schema_id, apply_calls, nullptr,
        &affected_should_fail, &affected_calls);
    engine.register_logical_adapter(adapter);

    mdbxc::sync::CodecBounds bounds;
    bounds.max_logical_delivery_frame_id_len = 8u;

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = db_uuid;
    envelope.origin_node_id = make_node(0x44);
    envelope.origin_sequence = 12;
    envelope.frame_id = "123456789";
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        adapter.schema_ref(), 1u, 0u, std::vector<std::uint8_t>()));

    const mdbxc::sync::LogicalApplyResult result =
        engine.apply_logical_delivery_envelope(envelope, &bounds);
    MDBXC_TEST_ASSERT(!result.ok);
    MDBXC_TEST_ASSERT(result.error.find(
                          "max_logical_delivery_frame_id_len") !=
                      std::string::npos);
    MDBXC_TEST_ASSERT(apply_calls == 0);
    MDBXC_TEST_ASSERT(affected_calls == 0);
    MDBXC_TEST_ASSERT(!table.contains(90));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_store_rejects_frame_id_bound() {
    const std::string path =
        "test_key_value_logical_delivery_store_bound.mdbx";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::CodecBounds bounds;
    bounds.max_logical_delivery_frame_id_len = 8u;

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = make_node(0xCF);
    envelope.origin_node_id = make_node(0x45);
    envelope.origin_sequence = 13;
    envelope.frame_id = "123456789";
    mdbxc::sync::LogicalSchemaRef ref;
    ref.schema_id = "app.logical_kv_delivery_store_bound.v1";
    ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
    ref.schema_version = 1;
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        ref, 1u, 0u, std::vector<std::uint8_t>()));

    bool threw = false;
    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        mdbxc::sync::LogicalDeliveryStore store(conn->env_handle());
        store.open(txn.handle());
        try {
            store.try_mark_applied(txn.handle(), envelope, &bounds);
        } catch (const std::length_error& e) {
            threw = std::string(e.what()).find(
                        "max_logical_delivery_frame_id_len") !=
                    std::string::npos;
        }
        txn.rollback();
    }
    MDBXC_TEST_ASSERT(threw);

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_store_lists_markers() {
    const std::string path =
        "test_key_value_logical_delivery_store_list.mdbx";
    const std::string dbi_name = "logical_key_value_delivery_store_list";
    const std::string schema_id = "app.logical_kv_delivery_store_list.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId db_uuid = make_node(0xD0);
    const mdbxc::sync::NodeId origin = make_node(0x46);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x47), db_uuid);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    CountingDeliveryLogicalAdapter adapter(table, schema_id, apply_calls);
    engine.register_logical_adapter(adapter);

    for (int i = 0; i < 2; ++i) {
        mdbxc::sync::LogicalDeliveryEnvelope envelope;
        envelope.destination_db_uuid = db_uuid;
        envelope.origin_node_id = origin;
        envelope.origin_sequence = static_cast<std::uint64_t>(30 + i);
        envelope.frame_id = i == 0 ? "inspect-a" : "inspect-b";
        envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
            adapter.schema_ref(), 1u, 0u, std::vector<std::uint8_t>()));
        const mdbxc::sync::LogicalApplyResult result =
            engine.apply_logical_delivery_envelope(envelope);
        MDBXC_TEST_ASSERT(result.ok);
    }
    MDBXC_TEST_ASSERT(apply_calls == 2);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::LogicalDeliveryStore store(conn->env_handle());
        store.open(txn.handle());
        MDBXC_TEST_ASSERT(store.count(txn.handle()) == 2u);
        const std::vector<mdbxc::sync::LogicalDeliveryMarkerInfo> one =
            store.list_markers(txn.handle(), 1u);
        MDBXC_TEST_ASSERT(one.size() == 1u);

        const std::vector<mdbxc::sync::LogicalDeliveryMarkerInfo> all =
            store.list_markers(txn.handle());
        MDBXC_TEST_ASSERT(all.size() == 2u);
        bool saw_a = false;
        bool saw_b = false;
        for (std::size_t i = 0; i < all.size(); ++i) {
            MDBXC_TEST_ASSERT(
                mdbxc::sync::compare_node_id(
                    all[i].destination_db_uuid, db_uuid) == 0);
            MDBXC_TEST_ASSERT(
                mdbxc::sync::compare_node_id(
                    all[i].origin_node_id, origin) == 0);
            MDBXC_TEST_ASSERT(
                all[i].frame_codec_version ==
                mdbxc::sync::LogicalChangeFrameCodec::codec_version());
            MDBXC_TEST_ASSERT(all[i].frame_bytes_size > 0u);
            if (all[i].frame_id == "inspect-a") {
                saw_a = all[i].origin_sequence == 30u;
            } else if (all[i].frame_id == "inspect-b") {
                saw_b = all[i].origin_sequence == 31u;
            }
        }
        MDBXC_TEST_ASSERT(saw_a);
        MDBXC_TEST_ASSERT(saw_b);
    }

    conn->disconnect();
    cleanup(path);
}

void run_logical_delivery_store_bad_marker_key_case(
        BadLogicalDeliveryMarkerKeyCase marker_case,
        const std::string& suffix) {
    const std::string path =
        "test_key_value_logical_delivery_bad_marker_" + suffix + ".mdbx";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::LogicalSchemaRef ref;
    ref.schema_id = "app.logical_kv_delivery_bad_marker.v1";
    ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
    ref.schema_version = 1;

    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.destination_db_uuid = make_node(0xD3);
    envelope.origin_node_id = make_node(0x4A);
    envelope.origin_sequence = 40;
    envelope.frame_id = "bad-marker-key";
    envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        ref, 1u, 0u, std::vector<std::uint8_t>()));

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        mdbxc::sync::LogicalDeliveryStore store(conn->env_handle());
        store.open(txn.handle());
        MDBXC_TEST_ASSERT(
            store.try_mark_applied(txn.handle(), envelope));

        std::vector<std::uint8_t> key;
        std::vector<std::uint8_t> value;
        copy_first_logical_delivery_marker(
            txn.handle(), store, key, value);
        MDBXC_TEST_ASSERT(key.size() > 40u);

        switch (marker_case) {
            case BadLogicalDeliveryMarkerKeySize:
                key.pop_back();
                break;
            case BadLogicalDeliveryMarkerKeyVersion:
                key[0] ^= 0x80u;
                break;
            case BadLogicalDeliveryMarkerKeyOrigin:
                key[2] ^= 0x80u;
                break;
            case BadLogicalDeliveryMarkerKeySequence:
                key[18] ^= 0x01u;
                break;
            case BadLogicalDeliveryMarkerKeyDigest:
                key[key.size() - 1u] ^= 0x01u;
                break;
        }
        put_raw_logical_delivery_marker(
            txn.handle(), store, key, value);
        txn.commit();
    }

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::LogicalDeliveryStore store(conn->env_handle());
        store.open(txn.handle());
        bool count_threw = false;
        try {
            (void)store.count(txn.handle());
        } catch (const std::runtime_error&) {
            count_threw = true;
        }
        MDBXC_TEST_ASSERT(count_threw);

        bool list_threw = false;
        try {
            (void)store.list_markers(txn.handle());
        } catch (const std::runtime_error&) {
            list_threw = true;
        }
        MDBXC_TEST_ASSERT(list_threw);
    }

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_delivery_store_rejects_bad_marker_keys() {
    run_logical_delivery_store_bad_marker_key_case(
        BadLogicalDeliveryMarkerKeySize, "size");
    run_logical_delivery_store_bad_marker_key_case(
        BadLogicalDeliveryMarkerKeyVersion, "version");
    run_logical_delivery_store_bad_marker_key_case(
        BadLogicalDeliveryMarkerKeyOrigin, "origin");
    run_logical_delivery_store_bad_marker_key_case(
        BadLogicalDeliveryMarkerKeySequence, "sequence");
    run_logical_delivery_store_bad_marker_key_case(
        BadLogicalDeliveryMarkerKeyDigest, "digest");
}

void test_logical_delivery_order_status_helper() {
    mdbxc::sync::LogicalDeliveryEnvelope envelope;
    envelope.origin_sequence = 5;
    envelope.frame_id = "frame-a";

    mdbxc::sync::LogicalDeliveryOrderResult result =
        mdbxc::sync::check_logical_delivery_order(envelope, 5);
    MDBXC_TEST_ASSERT(
        result.status == mdbxc::sync::LogicalDeliveryOrderStatus::InOrder);
    MDBXC_TEST_ASSERT(result.expected_sequence == 5u);
    MDBXC_TEST_ASSERT(result.observed_sequence == 5u);
    MDBXC_TEST_ASSERT(result.can_apply_without_buffering());

    result = mdbxc::sync::check_logical_delivery_order(envelope, 6);
    MDBXC_TEST_ASSERT(
        result.status ==
        mdbxc::sync::LogicalDeliveryOrderStatus::SequenceBehindWatermark);
    MDBXC_TEST_ASSERT(!result.can_apply_without_buffering());

    envelope.frame_id = "frame-b";
    result = mdbxc::sync::check_logical_delivery_order(envelope, 6);
    MDBXC_TEST_ASSERT(
        result.status ==
        mdbxc::sync::LogicalDeliveryOrderStatus::SequenceBehindWatermark);
    MDBXC_TEST_ASSERT(!result.can_apply_without_buffering());

    result = mdbxc::sync::check_logical_delivery_order(envelope, 4);
    MDBXC_TEST_ASSERT(
        result.status == mdbxc::sync::LogicalDeliveryOrderStatus::SequenceGap);
    MDBXC_TEST_ASSERT(!result.can_apply_without_buffering());
}

void test_key_value_logical_capture_session_discards_rollback() {
    const std::string path = "test_key_value_logical_adapter_session_rollback.mdbx";
    const std::string dbi_name = "logical_key_value_session_rollback";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x20), make_node(0xB0));
    engine.register_logical_schema("app.logical_kv_session_rollback.v1",
                                   make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_session_rollback.v1");

    std::vector<mdbxc::sync::LogicalChange> changes;
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->insert_or_assign(3, "three");
        MDBXC_TEST_ASSERT(session->pending_size() == 1u);
        session->rollback();
    }

    MDBXC_TEST_ASSERT(changes.empty());
    MDBXC_TEST_ASSERT(!table.contains(3));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_capture_session_requires_schema_marker() {
    const std::string path = "test_key_value_logical_adapter_session_marker.mdbx";
    const std::string dbi_name = "logical_key_value_session_marker";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x21), make_node(0xB1));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_session_marker.v1");

    bool caught = false;
    try {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
    } catch (const std::runtime_error&) {
        caught = true;
    }
    MDBXC_TEST_ASSERT(caught);
    MDBXC_TEST_ASSERT(!table.contains(4));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_capture_session_rejects_stale_marker() {
    const std::string path = "test_key_value_logical_adapter_session_stale.mdbx";
    const std::string dbi_name = "logical_key_value_session_stale";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x22), make_node(0xB2));
    engine.register_logical_schema("app.logical_kv_session_stale.v1",
                                   make_record(dbi_name, 1));
    engine.migrate_logical_schema("app.logical_kv_session_stale.v1",
                                  make_record(dbi_name, 1),
                                  make_record(dbi_name, 2));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter stale_adapter(
        table, "app.logical_kv_session_stale.v1", 1);

    bool caught = false;
    try {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            stale_adapter.begin_capture_session();
    } catch (const std::runtime_error&) {
        caught = true;
    }
    MDBXC_TEST_ASSERT(caught);
    MDBXC_TEST_ASSERT(!table.contains(5));

    IntStringAdapter current_adapter(
        table, "app.logical_kv_session_stale.v1", 2);
    std::vector<mdbxc::sync::LogicalChange> changes;
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            current_adapter.begin_capture_session();
        session->insert_or_assign(5, "five");
        session->commit(changes);
    }
    MDBXC_TEST_ASSERT(changes.size() == 1u);
    const std::pair<bool, std::string> found = table.find_compat(5);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "five");

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_capture_session_rejects_dbi_marker_mismatch() {
    const std::string path = "test_key_value_logical_adapter_session_dbi.mdbx";
    const std::string dbi_name = "logical_key_value_session_dbi";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x23), make_node(0xB3));
    engine.register_logical_schema("app.logical_kv_session_dbi.v1",
                                   make_record(dbi_name + "_other"));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_session_dbi.v1");

    bool caught = false;
    try {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
    } catch (const std::runtime_error&) {
        caught = true;
    }
    MDBXC_TEST_ASSERT(caught);
    MDBXC_TEST_ASSERT(!table.contains(6));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_capture_session_erases_output_on_commit_failure() {
    const std::string path = "test_key_value_logical_adapter_session_commit_fail.mdbx";
    const std::string dbi_name = "logical_key_value_session_commit_fail";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x24), make_node(0xB4));
    engine.register_logical_schema("app.logical_kv_session_commit_fail.v1",
                                   make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_session_commit_fail.v1");
    ThrowingFlushSink sink;
    conn->attach_sync_capture(&sink);

    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_delete(99));
    bool caught = false;
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->insert_or_assign(7, "seven");
        try {
            session->commit(changes);
        } catch (const std::runtime_error&) {
            caught = true;
        }
    }
    conn->detach_sync_capture();

    MDBXC_TEST_ASSERT(caught);
    MDBXC_TEST_ASSERT(changes.size() == 1u);
    MDBXC_TEST_ASSERT(!table.contains(7));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_capture_session_captures_clear() {
    const std::string path = "test_key_value_logical_adapter_session_clear.mdbx";
    const std::string dbi_name = "logical_key_value_session_clear";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x25), make_node(0xB5));
    engine.register_logical_schema("app.logical_kv_session_clear.v1",
                                   make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    table.insert_or_assign(1, "one");
    table.insert_or_assign(2, "two");
    IntStringAdapter adapter(table, "app.logical_kv_session_clear.v1");

    std::vector<mdbxc::sync::LogicalChange> changes;
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->clear();
        session->commit(changes);
    }

    MDBXC_TEST_ASSERT(changes.size() == 1u);
    MDBXC_TEST_ASSERT(changes[0].opcode ==
                      mdbxc::sync::opcode_value(
                          mdbxc::sync::KeyValueTableLogicalOpcode::Clear));
    MDBXC_TEST_ASSERT(table.count() == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_capture_session_fails_before_mutation() {
    const std::string path = "test_key_value_logical_adapter_session_range.mdbx";
    const std::string dbi_name = "logical_key_value_session_range";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn =
        mdbxc::Connection::create(cfg);

    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x26), make_node(0xB6));
    engine.register_logical_schema("app.logical_kv_session_range.v1",
                                   make_record(dbi_name));

    mdbxc::KeyValueTable<long long, std::string> table(conn, dbi_name);
    LongLongInt32StringAdapter adapter(
        table, "app.logical_kv_session_range.v1");

    const long long too_large =
        static_cast<long long>((std::numeric_limits<std::int32_t>::max)()) + 1;
    bool threw = false;
    {
        std::unique_ptr<LongLongInt32StringAdapter::LogicalCaptureSession>
            session = adapter.begin_capture_session();
        try {
            session->insert_or_assign(too_large, "too-large");
        } catch (const std::out_of_range&) {
            threw = true;
        }
        MDBXC_TEST_ASSERT(threw);
        MDBXC_TEST_ASSERT(session->pending_size() == 0u);
        session->rollback();
    }

    MDBXC_TEST_ASSERT(!table.contains(too_large));

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_adapter_rejects_malformed_payload() {
    const std::string path = "test_key_value_logical_adapter_malformed.mdbx";
    const std::string dbi_name = "logical_key_value_malformed";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_malformed.v1");
    mdbxc::sync::LogicalTableRegistry registry;
    registry.register_adapter(&adapter);

    mdbxc::sync::LogicalChange malformed = adapter.make_upsert(7, "seven");
    malformed.payload.pop_back();

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        std::vector<mdbxc::sync::LogicalChange> changes;
        changes.push_back(malformed);
        const mdbxc::sync::LogicalApplyResult result =
            registry.preflight_then_apply(txn.handle(), changes);
        MDBXC_TEST_ASSERT(!result.ok);
        MDBXC_TEST_ASSERT(result.error.find("payload") != std::string::npos);
        txn.rollback();
    }

    MDBXC_TEST_ASSERT(table.count() == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_adapter_uses_stable_payload() {
    const std::string path = "test_key_value_logical_adapter_payload.mdbx";
    const std::string dbi_name = "logical_key_value_payload";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_payload.v1");

    const mdbxc::sync::LogicalChange change =
        adapter.make_upsert(-1, "one");
    const std::uint8_t expected_raw[] = {
        4, 0, 0, 0,
        0xFF, 0xFF, 0xFF, 0xFF,
        3, 0, 0, 0,
        static_cast<std::uint8_t>('o'),
        static_cast<std::uint8_t>('n'),
        static_cast<std::uint8_t>('e')
    };
    const std::vector<std::uint8_t> expected(
        expected_raw,
        expected_raw + sizeof(expected_raw) / sizeof(expected_raw[0]));
    MDBXC_TEST_ASSERT(change.payload == expected);

    mdbxc::KeyValueTable<std::int32_t, std::uint64_t> fixed_table(
        conn, "logical_key_value_payload_fixed");
    typedef mdbxc::sync::KeyValueLogicalInt32Codec<std::int32_t>
        FixedInt32Codec;
    typedef mdbxc::sync::KeyValueLogicalUInt64Codec<std::uint64_t>
        FixedUInt64Codec;
    typedef mdbxc::sync::KeyValueTableLogicalAdapter<
        std::int32_t, std::uint64_t,
        FixedInt32Codec, FixedUInt64Codec> FixedAdapter;
    FixedAdapter fixed_adapter(
        fixed_table, "app.logical_kv_payload_fixed.v1");
    const mdbxc::sync::LogicalChange fixed_change =
        fixed_adapter.make_upsert(
            (std::numeric_limits<std::int32_t>::min)(),
            (std::numeric_limits<std::uint64_t>::max)());
    const std::uint8_t expected_fixed_raw[] = {
        4, 0, 0, 0,
        0x00, 0x00, 0x00, 0x80,
        8, 0, 0, 0,
        0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF
    };
    const std::vector<std::uint8_t> expected_fixed(
        expected_fixed_raw,
        expected_fixed_raw + sizeof(expected_fixed_raw) /
            sizeof(expected_fixed_raw[0]));
    MDBXC_TEST_ASSERT(fixed_change.payload == expected_fixed);

    mdbxc::KeyValueTable<long, std::string> long_table(
        conn, "logical_key_value_payload_long");
    typedef mdbxc::sync::KeyValueLogicalInt64Codec<long> LongInt64Codec;
    typedef mdbxc::sync::KeyValueTableLogicalAdapter<
        long, std::string, LongInt64Codec, StringValueCodec> LongAdapter;
    LongAdapter long_adapter(
        long_table, "app.logical_kv_payload_long.v1");
    const mdbxc::sync::LogicalChange long_change =
        long_adapter.make_upsert(42L, "forty-two");
    const std::uint8_t expected_long_raw[] = {
        8, 0, 0, 0,
        42, 0, 0, 0, 0, 0, 0, 0,
        9, 0, 0, 0,
        static_cast<std::uint8_t>('f'),
        static_cast<std::uint8_t>('o'),
        static_cast<std::uint8_t>('r'),
        static_cast<std::uint8_t>('t'),
        static_cast<std::uint8_t>('y'),
        static_cast<std::uint8_t>('-'),
        static_cast<std::uint8_t>('t'),
        static_cast<std::uint8_t>('w'),
        static_cast<std::uint8_t>('o')
    };
    const std::vector<std::uint8_t> expected_long(
        expected_long_raw,
        expected_long_raw + sizeof(expected_long_raw) /
            sizeof(expected_long_raw[0]));
    MDBXC_TEST_ASSERT(long_change.payload == expected_long);

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_adapter_decodes_literal_little_endian_payload() {
    const std::string path = "test_key_value_logical_adapter_literal.mdbx";
    const std::string dbi_name = "logical_key_value_literal";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_literal.v1");
    mdbxc::sync::LogicalTableRegistry registry;
    registry.register_adapter(&adapter);

    mdbxc::sync::LogicalChange literal;
    literal.schema = adapter.schema_ref();
    literal.opcode = mdbxc::sync::opcode_value(
        mdbxc::sync::KeyValueTableLogicalOpcode::Upsert);
    const std::uint8_t literal_payload[] = {
        4, 0, 0, 0,
        1, 0, 0, 0,
        3, 0, 0, 0,
        static_cast<std::uint8_t>('u'),
        static_cast<std::uint8_t>('n'),
        static_cast<std::uint8_t>('o')
    };
    literal.payload.assign(
        literal_payload,
        literal_payload + sizeof(literal_payload) /
            sizeof(literal_payload[0]));

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        std::vector<mdbxc::sync::LogicalChange> changes;
        changes.push_back(literal);
        const mdbxc::sync::LogicalApplyResult result =
            registry.preflight_then_apply(txn.handle(), changes);
        MDBXC_TEST_ASSERT(result.ok);
        txn.commit();
    }

    const std::pair<bool, std::string> found = table.find_compat(1);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "uno");

    conn->disconnect();
    cleanup(path);
}

void test_key_value_logical_apply_does_not_recapture_incoming_change() {
    const std::string path = "test_key_value_logical_adapter_capture.mdbx";
    const std::string dbi_name = "logical_key_value_capture";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0x44);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, make_node(0x55));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, "app.logical_kv_capture.v1");
    mdbxc::sync::LogicalTableRegistry registry;
    registry.register_adapter(&adapter);

    mdbxc::sync::ThreadLocalChangeAccumulator capture(conn);
    conn->attach_sync_capture(&capture);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        std::vector<mdbxc::sync::LogicalChange> changes;
        changes.push_back(adapter.make_upsert(10, "ten"));
        const mdbxc::sync::LogicalApplyResult result =
            registry.preflight_then_apply(txn.handle(), changes);
        MDBXC_TEST_ASSERT(result.ok);
        txn.commit();
    }

    table.insert_or_assign(11, "eleven");
    conn->detach_sync_capture();

    {
        auto txn = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::ChangeLogStore changelog(conn->env_handle());
        changelog.open(txn.handle());
        std::vector<std::uint8_t> raw;
        MDBXC_TEST_ASSERT(changelog.get(txn.handle(), node, 1, raw));
        MDBXC_TEST_ASSERT(!changelog.contains(txn.handle(), node, 2));
        const mdbxc::sync::ChangeBatch batch =
            mdbxc::sync::ChangeBatchCodec::decode(raw);
        MDBXC_TEST_ASSERT(batch.ops.size() == 1u);
        MDBXC_TEST_ASSERT(batch.ops[0].dbi_name == dbi_name);
        const std::string captured_value(
            batch.ops[0].value.begin(), batch.ops[0].value.end());
        MDBXC_TEST_ASSERT(captured_value == "eleven");
    }

    const std::pair<bool, std::string> logical_found = table.find_compat(10);
    MDBXC_TEST_ASSERT(logical_found.first);
    MDBXC_TEST_ASSERT(logical_found.second == "ten");

    conn->disconnect();
    cleanup(path);
}

void test_logical_outbox_persists_ordered_destination_streams() {
    const std::string path = "test_logical_outbox_ordered.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x91);
    const mdbxc::sync::DbId local_db = make_node(0xA1);
    const mdbxc::sync::DbId destination_a = make_node(0xB1);
    const mdbxc::sync::DbId destination_b = make_node(0xC1);

    {
        mdbxc::Config cfg;
        cfg.pathname = path;
        cfg.max_dbs = 16;
        cfg.no_subdir = true;
        std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, local_db);

        {
            mdbxc::Transaction txn =
                conn->transaction(mdbxc::TransactionMode::WRITABLE);
            mdbxc::sync::LogicalOutboxStore outbox(conn->env_handle());
            const mdbxc::sync::LogicalDeliveryEnvelope rolled_back =
                outbox.enqueue(txn.handle(), destination_a, destination_a,
                               local_node,
                               make_outbox_test_frame("app.outbox.rollback", 1u));
            MDBXC_TEST_ASSERT(rolled_back.origin_sequence == 1u);
            txn.rollback();
        }

        const mdbxc::sync::LogicalDeliveryEnvelope first =
            engine.enqueue_logical_delivery(
                destination_a, destination_a, make_outbox_test_frame("app.outbox.a", 2u));
        const mdbxc::sync::LogicalDeliveryEnvelope second =
            engine.enqueue_logical_delivery(
                destination_a, destination_a, make_outbox_test_frame("app.outbox.a", 3u));
        const mdbxc::sync::LogicalDeliveryEnvelope other_destination =
            engine.enqueue_logical_delivery(
                destination_b, destination_b, make_outbox_test_frame("app.outbox.b", 4u));
        MDBXC_TEST_ASSERT(first.origin_sequence == 1u);
        MDBXC_TEST_ASSERT(second.origin_sequence == 2u);
        MDBXC_TEST_ASSERT(other_destination.origin_sequence == 1u);
        MDBXC_TEST_ASSERT(first.origin_node_id == local_node);
        MDBXC_TEST_ASSERT(first.frame_id == "mdbxc-ordered-1");

        const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending_a =
            engine.pending_logical_deliveries(destination_a, destination_a);
        const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending_b =
            engine.pending_logical_deliveries(destination_b, destination_b);
        MDBXC_TEST_ASSERT(pending_a.size() == 2u);
        MDBXC_TEST_ASSERT(pending_a[0].origin_sequence == 1u);
        MDBXC_TEST_ASSERT(pending_a[1].origin_sequence == 2u);
        MDBXC_TEST_ASSERT(pending_b.size() == 1u);
        MDBXC_TEST_ASSERT(pending_b[0].origin_sequence == 1u);
        MDBXC_TEST_ASSERT(engine.logical_delivery_known_tail(destination_a, destination_a) == 2u);
        MDBXC_TEST_ASSERT(engine.logical_delivery_known_tail(destination_b, destination_b) == 1u);

        bool origin_mismatch_caught = false;
        {
            mdbxc::Transaction txn =
                conn->transaction(mdbxc::TransactionMode::WRITABLE);
            mdbxc::sync::LogicalOutboxStore outbox(conn->env_handle());
            try {
                outbox.enqueue(txn.handle(), destination_a, destination_a,
                               make_node(0x92),
                               make_outbox_test_frame("app.outbox.bad", 5u));
            } catch (const std::invalid_argument&) {
                origin_mismatch_caught = true;
            }
            txn.rollback();
        }
        MDBXC_TEST_ASSERT(origin_mismatch_caught);
        MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(destination_a, destination_a).size() ==
                          2u);

        MDBXC_TEST_ASSERT(
            engine.acknowledge_logical_deliveries(destination_a, destination_a, 1u) == 1u);
        MDBXC_TEST_ASSERT(
            engine.logical_delivery_acknowledged_through(destination_a, destination_a) == 1u);
        MDBXC_TEST_ASSERT(engine.logical_delivery_known_tail(destination_a, destination_a) == 2u);
        MDBXC_TEST_ASSERT(
            engine.acknowledge_logical_deliveries(destination_a, destination_a, 1u) == 0u);
        const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> after_ack =
            engine.pending_logical_deliveries(destination_a, destination_a);
        MDBXC_TEST_ASSERT(after_ack.size() == 1u);
        MDBXC_TEST_ASSERT(after_ack[0].origin_sequence == 2u);

        conn->disconnect();
    }

    {
        mdbxc::Config cfg;
        cfg.pathname = path;
        cfg.max_dbs = 16;
        cfg.no_subdir = true;
        std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, local_db);

        const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending =
            engine.pending_logical_deliveries(destination_a, destination_a);
        MDBXC_TEST_ASSERT(pending.size() == 1u);
        MDBXC_TEST_ASSERT(pending[0].origin_sequence == 2u);
        MDBXC_TEST_ASSERT(
            engine.logical_delivery_acknowledged_through(destination_a, destination_a) == 1u);
        MDBXC_TEST_ASSERT(engine.logical_delivery_known_tail(destination_a, destination_a) == 2u);
        const mdbxc::sync::LogicalDeliveryEnvelope next =
            engine.enqueue_logical_delivery(
                destination_a, destination_a, make_outbox_test_frame("app.outbox.a", 5u));
        MDBXC_TEST_ASSERT(next.origin_sequence == 3u);
        MDBXC_TEST_ASSERT(engine.logical_delivery_known_tail(destination_a, destination_a) == 3u);
        MDBXC_TEST_ASSERT(
            engine.acknowledge_logical_deliveries(destination_a, destination_a, 3u) == 2u);
        MDBXC_TEST_ASSERT(
            engine.pending_logical_deliveries(destination_a, destination_a).empty());
        MDBXC_TEST_ASSERT(
            engine.logical_delivery_acknowledged_through(destination_a, destination_a) == 3u);

        conn->disconnect();
    }

    cleanup(path);
}

void test_key_multi_value_automatic_capture_uses_receiver_neutral_journal() {
    const std::string path = "test_key_multi_value_automatic_capture.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x96);
    const mdbxc::sync::DbId local_db = make_node(0xA6);
    const mdbxc::sync::DbId destination = make_node(0xB6);
    const mdbxc::sync::NodeId receiver_b = make_node(0xC6);
    const mdbxc::sync::NodeId receiver_c = make_node(0xD6);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    mdbxc::KeyMultiValueTable<int, std::string> table(conn, "automatic_multi");
    IntStringMultiAdapter adapter(table, "app.automatic.multi.v3", 3u);
    engine.bind_key_multi_value_logical_capture(
        adapter, destination, make_key_multi_value_record("automatic_multi", 3u));
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

    table.insert(1, "one");
    table.insert(1, "two");
    MDBXC_TEST_ASSERT(table.erase_one(1, "one"));
    MDBXC_TEST_ASSERT(table.erase(1, "two") == 1u);
    table.clear();
    MDBXC_TEST_ASSERT(table.empty());
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 5u);
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(destination, receiver_b).empty());
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(destination, receiver_c).empty());

    MDBXC_TEST_ASSERT(engine.materialize_logical_journal(destination, receiver_b) == 5u);
    const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending =
        engine.pending_logical_deliveries(destination, receiver_b);
    MDBXC_TEST_ASSERT(pending.size() == 5u);
    MDBXC_TEST_ASSERT(pending[0].frame.changes.size() == 1u);
    MDBXC_TEST_ASSERT(pending[0].frame.changes[0].opcode ==
        mdbxc::sync::opcode_value(
            mdbxc::sync::KeyMultiValueLogicalOpcode::InsertOne));
    MDBXC_TEST_ASSERT(pending[2].frame.changes[0].opcode ==
        mdbxc::sync::opcode_value(
            mdbxc::sync::KeyMultiValueLogicalOpcode::EraseOneValue));
    MDBXC_TEST_ASSERT(pending[3].frame.changes[0].opcode ==
        mdbxc::sync::opcode_value(
            mdbxc::sync::KeyMultiValueLogicalOpcode::EraseAllValues));
    MDBXC_TEST_ASSERT(pending[4].frame.changes[0].opcode ==
        mdbxc::sync::opcode_value(
            mdbxc::sync::KeyMultiValueLogicalOpcode::Clear));

    MDBX_txn* raw = nullptr;
    MDBXC_TEST_ASSERT(mdbx_txn_begin(
        conn->env_handle(), nullptr, static_cast<MDBX_txn_flags_t>(0), &raw) ==
        MDBX_SUCCESS);
    bool rejected = false;
    try {
        table.insert(3, "raw", raw);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    MDBXC_TEST_ASSERT(rejected);
    MDBXC_TEST_ASSERT(mdbx_txn_commit(raw) == MDBX_SUCCESS);
    MDBXC_TEST_ASSERT(!table.contains(3));

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_automatic_capture_supports_manual_transactions() {
    const std::string path =
        "test_key_multi_value_automatic_manual_transactions.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0xC5);
    const mdbxc::sync::DbId local_db = make_node(0xD5);
    const mdbxc::sync::DbId destination = make_node(0xE5);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    mdbxc::KeyMultiValueTable<int, std::string> table(
        conn, "automatic_manual_transactions");
    IntStringMultiAdapter adapter(
        table, "app.automatic.manual.transactions.v3", 3u);
    engine.bind_key_multi_value_logical_capture(
        adapter, destination,
        make_key_multi_value_record(
            "automatic_manual_transactions", 3u));

    conn->begin(mdbxc::TransactionMode::WRITABLE);
    table.insert(1, "committed");
    conn->commit();
    MDBXC_TEST_ASSERT(table.contains(1, "committed"));
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 1u);

    conn->begin(mdbxc::TransactionMode::WRITABLE);
    table.insert(2, "rolled-back");
    conn->rollback();
    MDBXC_TEST_ASSERT(!table.contains(2, "rolled-back"));
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 1u);

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_automatic_capture_destroys_outside_connection_lock() {
    const std::string path =
        "test_key_multi_value_automatic_reentrant_capture_destroy.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0xC4);
    const mdbxc::sync::DbId local_db = make_node(0xD4);
    const mdbxc::sync::DbId destination = make_node(0xE4);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    bool capture_destroyed = false;
    mdbxc::KeyMultiValueTable<int, std::string> table(
        conn, "automatic_reentrant_capture_destroy");
    ReentrantDestroyMultiAdapter adapter(
        table, "app.automatic.reentrant.capture.destroy.v3", *conn,
        capture_destroyed);
    engine.bind_key_multi_value_logical_capture(
        adapter, destination,
        make_key_multi_value_record(
            "automatic_reentrant_capture_destroy", 3u));

    conn->disconnect();
    MDBXC_TEST_ASSERT(capture_destroyed);
    cleanup(path);
}

void test_key_multi_value_automatic_capture_rolls_back_codec_failure() {
    const std::string path = "test_key_multi_value_automatic_capture_failure.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x97);
    const mdbxc::sync::DbId local_db = make_node(0xA7);
    const mdbxc::sync::DbId destination = make_node(0xB7);
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    mdbxc::KeyMultiValueTable<int, std::string> table(conn, "automatic_failure");
    LateFailMultiAdapter adapter(table, "app.automatic.failure.v3", 3u);
    engine.bind_key_multi_value_logical_capture(
        adapter, destination, make_key_multi_value_record("automatic_failure", 3u));

    LateFailStringCodec::fail_on_value = true;
    bool failed = false;
    try {
        table.insert(1, "fail");
    } catch (const std::runtime_error&) {
        failed = true;
    }
    LateFailStringCodec::fail_on_value = false;
    MDBXC_TEST_ASSERT(failed);
    MDBXC_TEST_ASSERT(table.empty());
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_automatic_capture_rejects_public_suppression() {
    const std::string path = "test_key_multi_value_automatic_public_suppression.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x98);
    const mdbxc::sync::DbId local_db = make_node(0xA8);
    const mdbxc::sync::DbId destination = make_node(0xB8);
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);
    mdbxc::KeyMultiValueTable<int, std::string> table(conn, "automatic_suppression");
    IntStringMultiAdapter adapter(table, "app.automatic.suppression.v3", 3u);
    engine.bind_key_multi_value_logical_capture(
        adapter, destination,
        make_key_multi_value_record("automatic_suppression", 3u));

    bool write_rejected = false;
    bool commit_rejected = false;
    {
        mdbxc::Transaction txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
        {
            mdbxc::Connection::SyncCaptureSuppressionScope suppress(*conn,
                                                                      txn.handle());
            try {
                table.insert(1, "not-journaled", txn.handle());
            } catch (const std::logic_error&) {
                write_rejected = true;
            }
        }
        try {
            txn.commit();
        } catch (const std::logic_error&) {
            commit_rejected = true;
        }
    }
    MDBXC_TEST_ASSERT(write_rejected);
    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(table.empty());
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_automatic_capture_rejects_legacy_session() {
    const std::string path = "test_key_multi_value_automatic_legacy_session.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x99);
    const mdbxc::sync::DbId local_db = make_node(0xA9);
    const mdbxc::sync::DbId destination = make_node(0xB9);
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);
    mdbxc::KeyMultiValueTable<int, std::string> table(conn, "automatic_session");
    IntStringMultiAdapter adapter(table, "app.automatic.session.v3", 3u);
    engine.bind_key_multi_value_logical_capture(
        adapter, destination, make_key_multi_value_record("automatic_session", 3u));

    bool rejected = false;
    try {
        (void)adapter.begin_capture_session();
    } catch (const std::logic_error&) {
        rejected = true;
    }
    MDBXC_TEST_ASSERT(rejected);
    MDBXC_TEST_ASSERT(table.empty());
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_automatic_capture_rejects_direct_logical_apply() {
    const std::string path = "test_key_multi_value_automatic_direct_apply.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x9A);
    const mdbxc::sync::DbId local_db = make_node(0xAA);
    const mdbxc::sync::DbId destination = make_node(0xBA);
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);
    mdbxc::KeyMultiValueTable<int, std::string> table(
        conn, "automatic_direct_apply");
    IntStringMultiAdapter adapter(table, "app.automatic.direct.apply.v3", 3u);
    engine.bind_key_multi_value_logical_capture(
        adapter, destination,
        make_key_multi_value_record("automatic_direct_apply", 3u));

    bool commit_rejected = false;
    {
        mdbxc::Transaction txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
        const mdbxc::sync::LogicalApplyResult result = adapter.apply(
            txn.handle(), adapter.make_insert_one(1, "inbound"));
        MDBXC_TEST_ASSERT(!result.ok);
        try {
            txn.commit();
        } catch (const std::logic_error&) {
            commit_rejected = true;
        }
    }

    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(!table.contains(1, "inbound"));
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

    engine.register_logical_adapter(adapter);
    std::vector<mdbxc::sync::LogicalChange> changes;
    changes.push_back(adapter.make_insert_one(1, "inbound"));
    const mdbxc::sync::LogicalApplyResult engine_result =
        engine.apply_logical_changes(changes);
    MDBXC_TEST_ASSERT(engine_result.ok);
    MDBXC_TEST_ASSERT(table.contains(1, "inbound"));
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_automatic_capture_requires_rebind_after_reconnect() {
    const std::string path = "test_key_multi_value_automatic_reconnect.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x9A);
    const mdbxc::sync::DbId local_db = make_node(0xAA);
    const mdbxc::sync::DbId destination = make_node(0xBA);
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    {
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, local_db);
        mdbxc::KeyMultiValueTable<int, std::string> table(conn, "automatic_reconnect");
        IntStringMultiAdapter adapter(table, "app.automatic.reconnect.v3", 3u);
        engine.bind_key_multi_value_logical_capture(
            adapter, destination,
            make_key_multi_value_record("automatic_reconnect", 3u));
    }
    conn->disconnect();
    conn->connect();

    mdbxc::KeyMultiValueTable<int, std::string> reopened(conn, "automatic_reconnect");
    bool rejected = false;
    try {
        reopened.insert(1, "requires-rebind");
    } catch (const std::logic_error&) {
        rejected = true;
    }
    MDBXC_TEST_ASSERT(rejected);
    MDBXC_TEST_ASSERT(reopened.empty());

    conn->disconnect();
    cleanup(path);
}

void test_key_multi_value_automatic_capture_does_not_cross_reconnect_environments() {
    const std::string path_a = "test_key_multi_value_automatic_reconnect_a.mdbx";
    const std::string path_b = "test_key_multi_value_automatic_reconnect_b.mdbx";
    cleanup(path_a);
    cleanup(path_b);

    const mdbxc::sync::NodeId local_node = make_node(0x9B);
    const mdbxc::sync::DbId local_db = make_node(0xAB);
    const mdbxc::sync::DbId destination = make_node(0xBB);
    mdbxc::Config cfg_a;
    cfg_a.pathname = path_a;
    cfg_a.max_dbs = 20;
    cfg_a.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg_a);
    {
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, local_db);
        mdbxc::KeyMultiValueTable<int, std::string> table(conn, "same_name");
        IntStringMultiAdapter adapter(table, "app.automatic.environment.v3", 3u);
        engine.bind_key_multi_value_logical_capture(
            adapter, destination, make_key_multi_value_record("same_name", 3u));
    }
    conn->disconnect();

    mdbxc::Config cfg_b = cfg_a;
    cfg_b.pathname = path_b;
    conn->connect(cfg_b);
    mdbxc::KeyMultiValueTable<int, std::string> unbound(conn, "same_name");
    unbound.insert(1, "local-only");
    MDBXC_TEST_ASSERT(unbound.contains(1, "local-only"));

    conn->disconnect();
    cleanup(path_a);
    cleanup(path_b);
}

void test_key_ordered_multi_value_automatic_capture_uses_receiver_neutral_journal() {
    const std::string path =
        "test_key_ordered_multi_value_automatic_capture.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x9Cu);
    const mdbxc::sync::DbId local_db = make_node(0xACu);
    const mdbxc::sync::DbId destination = make_node(0xBCu);
    const mdbxc::sync::NodeId receiver_b = make_node(0xCCu);
    const mdbxc::sync::NodeId receiver_c = make_node(0xDCu);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record("automatic_ordered");
    record.ordered_delivery_origin_node_id = local_node;
    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(
        conn, "automatic_ordered");
    IntStringOrderedAdapter adapter(table, "app.automatic.ordered.v1");
    engine.bind_key_ordered_multi_value_logical_capture(
        adapter, destination, record);

    table.append(1, "first");
    table.insert(1, "second");
    std::vector<mdbxc::KeyOrderedMultiValueTable<int, std::string>::value_type>
        batch;
    batch.push_back(std::make_pair(2, std::string("third")));
    batch.push_back(std::make_pair(2, std::string("fourth")));
    table.append(batch);
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 3u);
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(destination, receiver_b).empty());
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(destination, receiver_c).empty());

    MDBXC_TEST_ASSERT(engine.materialize_logical_journal(destination, receiver_b) == 3u);
    MDBXC_TEST_ASSERT(engine.materialize_logical_journal(destination, receiver_c) == 3u);
    const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> receiver_b_pending =
        engine.pending_logical_deliveries(destination, receiver_b);
    const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> receiver_c_pending =
        engine.pending_logical_deliveries(destination, receiver_c);
    MDBXC_TEST_ASSERT(receiver_b_pending.size() == 3u);
    MDBXC_TEST_ASSERT(receiver_c_pending.size() == 3u);
    MDBXC_TEST_ASSERT(receiver_b_pending[0].frame.changes[0].opcode ==
        mdbxc::sync::opcode_value(
            mdbxc::sync::KeyOrderedMultiValueLogicalOpcode::AppendOne));
    MDBXC_TEST_ASSERT(receiver_b_pending[2].frame.changes.size() == 2u);

    bool destructive_rejected = false;
    try {
        (void)table.erase(1);
    } catch (const std::logic_error&) {
        destructive_rejected = true;
    }
    MDBXC_TEST_ASSERT(destructive_rejected);
    MDBXC_TEST_ASSERT(table.find(1).size() == 2u);

    bool raw_rejected = false;
    MDBX_txn* raw = nullptr;
    MDBXC_TEST_ASSERT(mdbx_txn_begin(
        conn->env_handle(), nullptr, static_cast<MDBX_txn_flags_t>(0), &raw) ==
        MDBX_SUCCESS);
    try {
        table.append(3, "raw", raw);
    } catch (const std::logic_error&) {
        raw_rejected = true;
    }
    MDBXC_TEST_ASSERT(mdbx_txn_commit(raw) == MDBX_SUCCESS);
    MDBXC_TEST_ASSERT(raw_rejected);
    MDBXC_TEST_ASSERT(!table.contains(3));

    bool write_rejected = false;
    bool commit_rejected = false;
    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        {
            mdbxc::Connection::SyncCaptureSuppressionScope suppress(
                *conn, txn.handle());
            try {
                table.append(3, "suppressed", txn.handle());
            } catch (const std::logic_error&) {
                write_rejected = true;
            }
        }
        try {
            txn.commit();
        } catch (const std::logic_error&) {
            commit_rejected = true;
        }
    }
    MDBXC_TEST_ASSERT(write_rejected);
    MDBXC_TEST_ASSERT(commit_rejected);
    MDBXC_TEST_ASSERT(!table.contains(3));
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 3u);

    bool legacy_rejected = false;
    try {
        (void)adapter.begin_capture_session();
    } catch (const std::logic_error&) {
        legacy_rejected = true;
    }
    MDBXC_TEST_ASSERT(legacy_rejected);

    bool direct_commit_rejected = false;
    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        const mdbxc::sync::LogicalApplyResult direct_result = adapter.apply(
            txn.handle(), adapter.make_append(4, "inbound"));
        MDBXC_TEST_ASSERT(!direct_result.ok);
        try {
            txn.commit();
        } catch (const std::logic_error&) {
            direct_commit_rejected = true;
        }
    }
    MDBXC_TEST_ASSERT(direct_commit_rejected);
    MDBXC_TEST_ASSERT(!table.contains(4));

    mdbxc::sync::LogicalSchemaRecord cutover_record = record;
    cutover_record.ordered_delivery_origin_node_id = make_node(0xECu);
    engine.migrate_logical_schema(
        adapter.schema_ref().schema_id, record, cutover_record);
    bool stale_origin_rejected = false;
    try {
        table.append(5, "must-rollback-after-cutover");
    } catch (const std::logic_error&) {
        stale_origin_rejected = true;
    }
    MDBXC_TEST_ASSERT(stale_origin_rejected);
    MDBXC_TEST_ASSERT(!table.contains(5));
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 3u);

    conn->disconnect();
    cleanup(path);
}

void test_key_ordered_multi_value_automatic_capture_rejects_non_authority() {
    const std::string path =
        "test_key_ordered_multi_value_automatic_non_authority.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x9Du);
    const mdbxc::sync::DbId local_db = make_node(0xADu);
    const mdbxc::sync::DbId destination = make_node(0xBDu);
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    mdbxc::sync::LogicalSchemaRecord record =
        make_key_ordered_multi_value_record("automatic_ordered_non_authority");
    record.ordered_delivery_origin_node_id = make_node(0xEDu);
    mdbxc::KeyOrderedMultiValueTable<int, std::string> table(
        conn, "automatic_ordered_non_authority");
    IntStringOrderedAdapter adapter(
        table, "app.automatic.ordered.non-authority.v1");
    bool rejected = false;
    try {
        engine.bind_key_ordered_multi_value_logical_capture(
            adapter, destination, record);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    MDBXC_TEST_ASSERT(rejected);

    table.append(1, "local-only");
    MDBXC_TEST_ASSERT(table.contains(1, "local-only"));
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

    conn->disconnect();
    cleanup(path);
}

void test_logical_journal_separates_capture_from_routing() {
    const std::string path = "test_logical_journal_routing.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x93);
    const mdbxc::sync::DbId local_db = make_node(0xA3);
    const mdbxc::sync::DbId destination = make_node(0xB3);
    const mdbxc::sync::NodeId receiver_b = make_node(0xC3);
    const mdbxc::sync::NodeId receiver_c = make_node(0xD3);

    {
        mdbxc::Config cfg;
        cfg.pathname = path;
        cfg.max_dbs = 20;
        cfg.no_subdir = true;
        std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, local_db);

        const mdbxc::sync::LogicalDeliveryEnvelope first =
            engine.append_logical_journal(
                destination, make_outbox_test_frame("app.journal", 1u));
        const mdbxc::sync::LogicalDeliveryEnvelope second =
            engine.append_logical_journal(
                destination, make_outbox_test_frame("app.journal", 2u));
        MDBXC_TEST_ASSERT(first.origin_sequence == 1u);
        MDBXC_TEST_ASSERT(second.origin_sequence == 2u);
        MDBXC_TEST_ASSERT(first.frame_id == "mdbxc-ordered-1");
        MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 2u);
        MDBXC_TEST_ASSERT(
            engine.pending_logical_deliveries(destination, receiver_b).empty());
        MDBXC_TEST_ASSERT(
            engine.pending_logical_deliveries(destination, receiver_c).empty());

        {
            mdbxc::Transaction txn =
                conn->transaction(mdbxc::TransactionMode::WRITABLE);
            MDBXC_TEST_ASSERT(engine.materialize_logical_journal(
                txn.handle(), destination, receiver_b, 1u) == 1u);
            txn.rollback();
        }
        MDBXC_TEST_ASSERT(
            engine.pending_logical_deliveries(destination, receiver_b).empty());

        MDBXC_TEST_ASSERT(engine.materialize_logical_journal(
            destination, receiver_b, 1u) == 1u);
        MDBXC_TEST_ASSERT(engine.materialize_logical_journal(
            destination, receiver_b) == 1u);
        MDBXC_TEST_ASSERT(engine.materialize_logical_journal(
            destination, receiver_b) == 0u);
        MDBXC_TEST_ASSERT(engine.materialize_logical_journal(
            destination, receiver_c) == 2u);

        const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending_b =
            engine.pending_logical_deliveries(destination, receiver_b);
        const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending_c =
            engine.pending_logical_deliveries(destination, receiver_c);
        MDBXC_TEST_ASSERT(pending_b.size() == 2u);
        MDBXC_TEST_ASSERT(pending_c.size() == 2u);
        MDBXC_TEST_ASSERT(pending_b[0].origin_sequence == 1u);
        MDBXC_TEST_ASSERT(pending_b[1].origin_sequence == 2u);
        MDBXC_TEST_ASSERT(pending_c[0].origin_sequence == 1u);
        MDBXC_TEST_ASSERT(pending_c[1].origin_sequence == 2u);
        MDBXC_TEST_ASSERT(mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(
            pending_b[0]) == mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(first));
        MDBXC_TEST_ASSERT(mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(
            pending_c[1]) == mdbxc::sync::LogicalDeliveryEnvelopeCodec::encode(second));
        MDBXC_TEST_ASSERT(engine.acknowledge_logical_deliveries(
            destination, receiver_b, 1u) == 1u);
        MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(
            destination, receiver_b).size() == 1u);

        conn->disconnect();
    }

    {
        mdbxc::Config cfg;
        cfg.pathname = path;
        cfg.max_dbs = 20;
        cfg.no_subdir = true;
        std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, local_db);

        MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 2u);
        MDBXC_TEST_ASSERT(engine.materialize_logical_journal(
            destination, receiver_b) == 0u);
        MDBXC_TEST_ASSERT(engine.materialize_logical_journal(
            destination, receiver_c) == 0u);
        MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(
            destination, receiver_b).size() == 1u);
        MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(
            destination, receiver_c).size() == 2u);

        conn->disconnect();
    }

    cleanup(path);
}

void test_logical_journal_is_lazy_for_raw_sync_capacity() {
    const std::string raw_path = "test_logical_journal_raw_capacity.mdbx";
    const std::string journal_path = "test_logical_journal_lazy_create.mdbx";
    cleanup(raw_path);
    cleanup(journal_path);

    const mdbxc::sync::NodeId local_node = make_node(0x94);
    const mdbxc::sync::DbId local_db = make_node(0xA4);
    const mdbxc::sync::DbId destination = make_node(0xB4);

    {
        mdbxc::Config cfg;
        cfg.pathname = raw_path;
        cfg.max_dbs = 9;
        cfg.no_subdir = true;
        std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, local_db);

        mdbxc::KeyValueTable<int, int> records(conn, "raw_records");
        mdbxc::sync::ThreadLocalChangeAccumulator capture(conn);
        conn->attach_sync_capture(&capture);
        records.insert_or_assign(1, 10);
        conn->detach_sync_capture();

        mdbxc::sync::PullRequest request;
        request.requester = make_node(0xC4);
        request.db_id = local_db;
        const mdbxc::sync::PullResponse response = engine.handle_pull(request);
        MDBXC_TEST_ASSERT(response.ok);
        MDBXC_TEST_ASSERT(response.batches.size() == 1u);
        MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

        conn->disconnect();
    }

    {
        mdbxc::Config cfg;
        cfg.pathname = journal_path;
        cfg.max_dbs = 12;
        cfg.no_subdir = true;
        std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(local_node, local_db);
        MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

        const mdbxc::sync::LogicalDeliveryEnvelope envelope =
            engine.append_logical_journal(
                destination, make_outbox_test_frame("app.journal.lazy", 1u));
        MDBXC_TEST_ASSERT(envelope.origin_sequence == 1u);
        MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 1u);

        conn->disconnect();
    }

    cleanup(raw_path);
    cleanup(journal_path);
}

void test_logical_journal_rejects_legacy_outbox_state() {
    const std::string path = "test_logical_journal_legacy_outbox.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x95);
    const mdbxc::sync::DbId local_db = make_node(0xA5);
    const mdbxc::sync::DbId destination = make_node(0xB5);
    const mdbxc::sync::NodeId receiver = make_node(0xC5);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 12;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        mdbxc::sync::LogicalOutboxStore outbox(conn->env_handle());
        const MDBX_dbi dbi = outbox.handle(txn.handle());
        std::vector<std::uint8_t> key;
        key.reserve(2u + destination.size() + receiver.size());
        key.push_back(3u);
        key.push_back(1u);
        key.insert(key.end(), destination.begin(), destination.end());
        key.insert(key.end(), receiver.begin(), receiver.end());
        std::vector<std::uint8_t> value;
        mdbxc::sync::detail::append_u16_le(value, 1u);
        mdbxc::sync::detail::append_u64_le(value, 0u);
        mdbxc::sync::detail::append_u64_le(value, 0u);
        value.insert(value.end(), local_node.begin(), local_node.end());
        MDBX_val raw_key = { key.empty() ? nullptr : &key[0], key.size() };
        MDBX_val raw_value = {
            value.empty() ? nullptr : &value[0], value.size()
        };
        MDBXC_TEST_ASSERT(mdbx_put(txn.handle(), dbi, &raw_key, &raw_value,
                                   MDBX_UPSERT) == MDBX_SUCCESS);
        txn.commit();
    }

    bool append_rejected = false;
    try {
        (void)engine.append_logical_journal(
            destination, make_outbox_test_frame("app.journal.legacy", 1u));
    } catch (const std::logic_error&) {
        append_rejected = true;
    }
    MDBXC_TEST_ASSERT(append_rejected);

    bool enqueue_rejected = false;
    try {
        (void)engine.enqueue_logical_delivery(
            destination, receiver,
            make_outbox_test_frame("app.journal.legacy", 2u));
    } catch (const std::logic_error&) {
        enqueue_rejected = true;
    }
    MDBXC_TEST_ASSERT(enqueue_rejected);
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 0u);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::LogicalOutboxStore outbox(conn->env_handle());
        MDBXC_TEST_ASSERT(outbox.has_persistent_state(txn.handle()));
        MDBXC_TEST_ASSERT(outbox.known_tail(
            txn.handle(), destination, receiver) == 0u);
    }

    conn->disconnect();
    cleanup(path);
}

void test_logical_journal_hot_append_uses_layout_marker() {
    const std::string path = "test_logical_journal_layout_marker.mdbx";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0x96);
    const mdbxc::sync::DbId local_db = make_node(0xA6);
    const mdbxc::sync::DbId destination = make_node(0xB6);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 12;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    const mdbxc::sync::LogicalDeliveryEnvelope first =
        engine.append_logical_journal(
            destination, make_outbox_test_frame("app.journal.marker", 1u));
    MDBXC_TEST_ASSERT(first.origin_sequence == 1u);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        MDBX_dbi journal_dbi = 0;
        mdbxc::check_mdbx(mdbx_dbi_open(
            txn.handle(), "_mdbxc_logical_journal",
            static_cast<MDBX_db_flags_t>(0), &journal_dbi),
            "LogicalJournalStore marker test DBI open failed");
        std::uint8_t invalid_key_byte = 0xFFu;
        std::uint8_t invalid_value_byte = 0u;
        MDBX_val invalid_key = {
            &invalid_key_byte, 1u
        };
        MDBX_val invalid_value = {
            &invalid_value_byte, 1u
        };
        MDBXC_TEST_ASSERT(mdbx_put(
            txn.handle(), journal_dbi, &invalid_key, &invalid_value,
            MDBX_NOOVERWRITE) == MDBX_SUCCESS);
        txn.commit();
    }

    const mdbxc::sync::LogicalDeliveryEnvelope second =
        engine.append_logical_journal(
            destination, make_outbox_test_frame("app.journal.marker", 2u));
    MDBXC_TEST_ASSERT(second.origin_sequence == 2u);
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(destination) == 2u);

    conn->disconnect();
    cleanup(path);
}

void test_logical_outbox_acknowledgement_accepts_recovered_sparse_route() {
    const std::string path = "test_logical_outbox_acknowledgement_gap.mdbx";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    const mdbxc::sync::NodeId local_node = make_node(0xD1);
    const mdbxc::sync::DbId local_db = make_node(0xE1);
    const mdbxc::sync::DbId destination = make_node(0xF1);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);
    engine.enqueue_logical_delivery(
        destination, destination, make_outbox_test_frame("app.outbox.gap", 1u));
    engine.enqueue_logical_delivery(
        destination, destination, make_outbox_test_frame("app.outbox.gap", 2u));
    engine.enqueue_logical_delivery(
        destination, destination, make_outbox_test_frame("app.outbox.gap", 3u));

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        mdbxc::sync::LogicalOutboxStore outbox(conn->env_handle());
        const MDBX_dbi dbi = outbox.handle(txn.handle());
        std::vector<std::uint8_t> key;
        key.reserve(2u + destination.size() + destination.size() + 8u);
        key.push_back(3u);
        key.push_back(2u);
        key.insert(key.end(), destination.begin(), destination.end());
        key.insert(key.end(), destination.begin(), destination.end());
        mdbxc::sync::detail::append_u64_be(key, 2u);
        MDBX_val raw_key = {
            key.empty() ? nullptr : &key[0],
            key.size()
        };
        MDBXC_TEST_ASSERT(mdbx_del(txn.handle(), dbi, &raw_key, nullptr) ==
                          MDBX_SUCCESS);
        txn.commit();
    }

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        mdbxc::sync::LogicalOutboxStore outbox(conn->env_handle());
        MDBXC_TEST_ASSERT(outbox.acknowledge_through(
            txn.handle(), destination, destination, 3u) == 2u);
        txn.commit();
    }

    MDBXC_TEST_ASSERT(
        engine.logical_delivery_acknowledged_through(destination, destination) == 3u);
    const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending =
        engine.pending_logical_deliveries(destination, destination);
    MDBXC_TEST_ASSERT(pending.empty());

    conn->disconnect();
    cleanup(path);
}

void test_logical_outbox_acknowledgement_missing_tail_preserves_caller_transaction() {
    const std::string path = "test_logical_outbox_acknowledgement_missing_tail.mdbx";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    const mdbxc::sync::NodeId local_node = make_node(0xD2);
    const mdbxc::sync::DbId local_db = make_node(0xE2);
    const mdbxc::sync::DbId destination = make_node(0xF2);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);
    engine.enqueue_logical_delivery(
        destination, destination, make_outbox_test_frame("app.outbox.missing-tail", 1u));
    engine.enqueue_logical_delivery(
        destination, destination, make_outbox_test_frame("app.outbox.missing-tail", 2u));
    engine.enqueue_logical_delivery(
        destination, destination, make_outbox_test_frame("app.outbox.missing-tail", 3u));

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        mdbxc::sync::LogicalOutboxStore outbox(conn->env_handle());
        const MDBX_dbi dbi = outbox.handle(txn.handle());
        std::vector<std::uint8_t> key;
        key.reserve(2u + destination.size() + destination.size() + 8u);
        key.push_back(3u);
        key.push_back(2u);
        key.insert(key.end(), destination.begin(), destination.end());
        key.insert(key.end(), destination.begin(), destination.end());
        mdbxc::sync::detail::append_u64_be(key, 3u);
        MDBX_val raw_key = {
            key.empty() ? nullptr : &key[0],
            key.size()
        };
        MDBXC_TEST_ASSERT(mdbx_del(txn.handle(), dbi, &raw_key, nullptr) ==
                          MDBX_SUCCESS);
        txn.commit();
    }

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::WRITABLE);
        mdbxc::sync::LogicalOutboxStore outbox(conn->env_handle());
        bool rejected = false;
        try {
            outbox.acknowledge_through(txn.handle(), destination, destination,
                                       3u);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        MDBXC_TEST_ASSERT(rejected);
        txn.commit();
    }

    MDBXC_TEST_ASSERT(
        engine.logical_delivery_acknowledged_through(destination, destination) == 0u);
    const std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending =
        engine.pending_logical_deliveries(destination, destination);
    MDBXC_TEST_ASSERT(pending.size() == 2u);
    MDBXC_TEST_ASSERT(pending[0].origin_sequence == 1u);
    MDBXC_TEST_ASSERT(pending[1].origin_sequence == 2u);

    conn->disconnect();
    cleanup(path);
}

void test_ordered_logical_delivery_enforces_receiver_frontier() {
    const std::string path = "test_ordered_logical_delivery.mdbx";
    const std::string dbi_name = "ordered_logical_delivery";
    const std::string schema_id = "app.ordered_logical_delivery.v1";
    cleanup(path);

    const mdbxc::sync::NodeId local_node = make_node(0xD1);
    const mdbxc::sync::DbId local_db = make_node(0xE1);
    const mdbxc::sync::NodeId remote_node = make_node(0xF1);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    CountingDeliveryLogicalAdapter adapter(table, schema_id, apply_calls);
    engine.register_logical_adapter(adapter);

    const mdbxc::sync::LogicalDeliveryHello hello =
        engine.logical_delivery_hello();
    MDBXC_TEST_ASSERT(hello.node_id == local_node);
    MDBXC_TEST_ASSERT(hello.db_uuid == local_db);
    MDBXC_TEST_ASSERT(hello.capabilities.supports(
        mdbxc::sync::LogicalDeliveryCapability::OrderedDelivery));

    mdbxc::sync::LogicalSchemaRef ref;
    ref.schema_id = schema_id;
    ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
    ref.schema_version = 1u;
    const std::vector<std::uint8_t> payload;

    mdbxc::sync::LogicalDeliveryEnvelope first;
    first.destination_db_uuid = local_db;
    first.origin_node_id = remote_node;
    first.origin_sequence = 1u;
    first.frame_id = "ordered-1";
    first.frame.changes.push_back(
        mdbxc::sync::LogicalChange(ref, 1u, 0u, payload));
    mdbxc::sync::LogicalDeliveryEnvelope second = first;
    second.origin_sequence = 2u;
    second.frame_id = "ordered-2";

    const mdbxc::sync::LogicalDeliveryAcknowledgement gap =
        engine.apply_ordered_logical_delivery_envelope(second);
    MDBXC_TEST_ASSERT(!gap.ok);
    MDBXC_TEST_ASSERT(gap.retryable);
    MDBXC_TEST_ASSERT(gap.acknowledged_through == 0u);
    MDBXC_TEST_ASSERT(apply_calls == 0);

    mdbxc::sync::CodecBounds small_error_bounds;
    small_error_bounds.max_error_len = 8u;
    const mdbxc::sync::LogicalDeliveryAcknowledgement bounded_gap =
        engine.apply_ordered_logical_delivery_envelope(
            second, &small_error_bounds);
    MDBXC_TEST_ASSERT(!bounded_gap.ok);
    MDBXC_TEST_ASSERT(bounded_gap.error.size() == 8u);
    const std::vector<std::uint8_t> encoded_bounded_gap =
        mdbxc::sync::LogicalDeliveryProtocolCodec::encode_acknowledgement(
            bounded_gap, &small_error_bounds);
    const mdbxc::sync::LogicalDeliveryAcknowledgement decoded_bounded_gap =
        mdbxc::sync::LogicalDeliveryProtocolCodec::decode_acknowledgement(
            encoded_bounded_gap, &small_error_bounds);
    MDBXC_TEST_ASSERT(decoded_bounded_gap.error == bounded_gap.error);

    const mdbxc::sync::LogicalDeliveryAcknowledgement first_ack =
        engine.apply_ordered_logical_delivery_envelope(first);
    MDBXC_TEST_ASSERT(first_ack.ok);
    MDBXC_TEST_ASSERT(first_ack.acknowledged_through == 1u);
    MDBXC_TEST_ASSERT(apply_calls == 1);

    const mdbxc::sync::LogicalDeliveryAcknowledgement duplicate =
        engine.apply_ordered_logical_delivery_envelope(first);
    MDBXC_TEST_ASSERT(duplicate.ok);
    MDBXC_TEST_ASSERT(duplicate.acknowledged_through == 1u);
    MDBXC_TEST_ASSERT(apply_calls == 1);

    const mdbxc::sync::LogicalDeliveryAcknowledgement second_ack =
        engine.apply_ordered_logical_delivery_envelope(second);
    MDBXC_TEST_ASSERT(second_ack.ok);
    MDBXC_TEST_ASSERT(second_ack.acknowledged_through == 2u);
    MDBXC_TEST_ASSERT(apply_calls == 2);

    mdbxc::sync::LogicalDeliveryEnvelope fourth = second;
    fourth.origin_sequence = 4u;
    fourth.frame_id = "ordered-4";
    const auto later_gap = engine.apply_ordered_logical_delivery_envelope(fourth);
    MDBXC_TEST_ASSERT(!later_gap.ok && later_gap.retryable);
    MDBXC_TEST_ASSERT(later_gap.acknowledged_through == 2u);

    const mdbxc::sync::LogicalDeliveryAcknowledgement receiver_ahead_duplicate =
        engine.apply_ordered_logical_delivery_envelope(first);
    MDBXC_TEST_ASSERT(receiver_ahead_duplicate.ok);
    MDBXC_TEST_ASSERT(receiver_ahead_duplicate.acknowledged_through == 1u);
    mdbxc::sync::validate_logical_delivery_acknowledgement_for_delivery(
        receiver_ahead_duplicate, first, local_node);
    const std::vector<std::uint8_t> encoded_receiver_ahead_duplicate =
        mdbxc::sync::LogicalDeliveryProtocolCodec::encode_acknowledgement(
            receiver_ahead_duplicate);
    const mdbxc::sync::LogicalDeliveryAcknowledgement
        decoded_receiver_ahead_duplicate =
            mdbxc::sync::LogicalDeliveryProtocolCodec::decode_acknowledgement(
                encoded_receiver_ahead_duplicate);
    mdbxc::sync::validate_logical_delivery_acknowledgement_for_delivery(
        decoded_receiver_ahead_duplicate, first, local_node);
    MDBXC_TEST_ASSERT(apply_calls == 2);

    mdbxc::sync::LogicalDeliveryCapabilities cumulative_sender;
    cumulative_sender.flags = static_cast<std::uint64_t>(
        mdbxc::sync::LogicalDeliveryCapability::CumulativeAcknowledgement);
    const mdbxc::sync::LogicalDeliveryAcknowledgement cumulative_duplicate =
        engine.apply_ordered_logical_delivery_envelope(
            first, &cumulative_sender);
    MDBXC_TEST_ASSERT(cumulative_duplicate.ok);
    MDBXC_TEST_ASSERT(cumulative_duplicate.acknowledged_through == 2u);
    mdbxc::sync::validate_logical_delivery_acknowledgement_for_sender(
        cumulative_duplicate, first, local_node, 2u, true);
    MDBXC_TEST_ASSERT(apply_calls == 2);

    const std::size_t pruned =
        engine.prune_ordered_logical_delivery_markers(remote_node);
    MDBXC_TEST_ASSERT(pruned == 2u);
    const mdbxc::sync::LogicalDeliveryAcknowledgement pruned_duplicate =
        engine.apply_ordered_logical_delivery_envelope(first);
    MDBXC_TEST_ASSERT(!pruned_duplicate.ok);
    MDBXC_TEST_ASSERT(!pruned_duplicate.retryable);
    MDBXC_TEST_ASSERT(pruned_duplicate.acknowledged_through == 0u);
    MDBXC_TEST_ASSERT(apply_calls == 2);

    mdbxc::sync::LogicalDeliveryEnvelope wrong_destination = second;
    wrong_destination.destination_db_uuid = make_node(0x01);
    wrong_destination.origin_sequence = 3u;
    wrong_destination.frame_id = "ordered-wrong-destination";
    const mdbxc::sync::LogicalDeliveryAcknowledgement rejected =
        engine.apply_ordered_logical_delivery_envelope(wrong_destination);
    MDBXC_TEST_ASSERT(!rejected.ok);
    MDBXC_TEST_ASSERT(!rejected.retryable);
    MDBXC_TEST_ASSERT(apply_calls == 2);

    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::LogicalDeliveryOrderStore order(conn->env_handle());
        MDBXC_TEST_ASSERT(order.last_applied(txn.handle(), remote_node) == 2u);
    }

    conn->disconnect();
    cleanup(path);
}

void test_ordered_logical_delivery_dispatch_cleans_outbox_and_markers() {
    const std::string sender_path = "test_ordered_logical_sender.mdbx";
    const std::string receiver_path = "test_ordered_logical_receiver.mdbx";
    const std::string dbi_name = "ordered_logical_dispatch";
    const std::string schema_id = "app.ordered_logical_dispatch.v1";
    cleanup(sender_path);
    cleanup(receiver_path);

    mdbxc::Config sender_cfg;
    sender_cfg.pathname = sender_path;
    sender_cfg.max_dbs = 20;
    sender_cfg.no_subdir = true;
    mdbxc::Config receiver_cfg = sender_cfg;
    receiver_cfg.pathname = receiver_path;
    std::shared_ptr<mdbxc::Connection> sender_conn =
        mdbxc::Connection::create(sender_cfg);
    std::shared_ptr<mdbxc::Connection> receiver_conn =
        mdbxc::Connection::create(receiver_cfg);

    const mdbxc::sync::NodeId sender_node = make_node(0x11);
    const mdbxc::sync::NodeId receiver_node = make_node(0x21);
    const mdbxc::sync::DbId sender_db = make_node(0x31);
    const mdbxc::sync::DbId receiver_db = make_node(0x41);
    mdbxc::sync::SyncEngine sender(sender_conn);
    mdbxc::sync::SyncEngine receiver(receiver_conn);
    sender.initialize_local_identity(sender_node, sender_db);
    receiver.initialize_local_identity(receiver_node, receiver_db);
    receiver.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(receiver_conn, dbi_name);
    int apply_calls = 0;
    CountingDeliveryLogicalAdapter adapter(table, schema_id, apply_calls);
    receiver.register_logical_adapter(adapter);

    mdbxc::sync::LogicalSchemaRef ref;
    ref.schema_id = schema_id;
    ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
    ref.schema_version = 1u;
    const std::vector<std::uint8_t> payload;
    mdbxc::sync::LogicalChangeFrame frame;
    frame.changes.push_back(mdbxc::sync::LogicalChange(ref, 1u, 0u, payload));
    sender.enqueue_logical_delivery(receiver_db, receiver_node, frame);
    sender.enqueue_logical_delivery(receiver_db, receiver_node, frame);

    mdbxc::sync::DirectLogicalDeliveryPeer peer(receiver);
    const mdbxc::sync::LogicalDeliveryDispatchResult dispatched =
        sender.deliver_pending_logical_deliveries(peer, receiver_db,
                                                  receiver_node);
    MDBXC_TEST_ASSERT(dispatched.ok);
    MDBXC_TEST_ASSERT(dispatched.delivered == 2u);
    MDBXC_TEST_ASSERT(dispatched.acknowledged_through == 2u);
    MDBXC_TEST_ASSERT(sender.pending_logical_deliveries(receiver_db, receiver_node).empty());
    MDBXC_TEST_ASSERT(apply_calls == 2);

    MDBXC_TEST_ASSERT(
        receiver.prune_ordered_logical_delivery_markers(sender_node) == 2u);
    {
        mdbxc::Transaction txn =
            receiver_conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::LogicalDeliveryStore delivery(receiver_conn->env_handle());
        MDBXC_TEST_ASSERT(delivery.count(txn.handle()) == 0u);
        MDBXC_TEST_ASSERT(delivery.watermark(txn.handle(), sender_node) == 2u);
    }

    sender_conn->disconnect();
    receiver_conn->disconnect();
    cleanup(sender_path);
    cleanup(receiver_path);
}

void test_cumulative_logical_delivery_acknowledgement_recovers_after_restart() {
    const std::string sender_path = "test_cumulative_logical_sender.mdbx";
    const std::string receiver_path = "test_cumulative_logical_receiver.mdbx";
    const std::string dbi_name = "cumulative_logical_dispatch";
    const std::string schema_id = "app.cumulative_logical_dispatch.v1";
    cleanup(sender_path);
    cleanup(receiver_path);

    mdbxc::Config sender_cfg;
    sender_cfg.pathname = sender_path;
    sender_cfg.max_dbs = 20;
    sender_cfg.no_subdir = true;
    mdbxc::Config receiver_cfg = sender_cfg;
    receiver_cfg.pathname = receiver_path;
    std::shared_ptr<mdbxc::Connection> sender_conn =
        mdbxc::Connection::create(sender_cfg);
    std::shared_ptr<mdbxc::Connection> receiver_conn =
        mdbxc::Connection::create(receiver_cfg);

    const mdbxc::sync::NodeId sender_node = make_node(0x51);
    const mdbxc::sync::NodeId receiver_node = make_node(0x61);
    const mdbxc::sync::DbId sender_db = make_node(0x71);
    const mdbxc::sync::DbId receiver_db = make_node(0x81);
    mdbxc::sync::SyncEngine receiver(receiver_conn);
    receiver.initialize_local_identity(receiver_node, receiver_db);
    receiver.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(receiver_conn, dbi_name);
    int apply_calls = 0;
    CountingDeliveryLogicalAdapter adapter(table, schema_id, apply_calls);
    receiver.register_logical_adapter(adapter);

    mdbxc::sync::LogicalSchemaRef ref;
    ref.schema_id = schema_id;
    ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
    ref.schema_version = 1u;
    mdbxc::sync::LogicalChangeFrame frame;
    frame.changes.push_back(mdbxc::sync::LogicalChange(
        ref, 1u, 0u, std::vector<std::uint8_t>()));
    std::vector<mdbxc::sync::LogicalDeliveryEnvelope> pending;
    {
        mdbxc::sync::SyncEngine sender(sender_conn);
        sender.initialize_local_identity(sender_node, sender_db);
        sender.enqueue_logical_delivery(receiver_db, receiver_node, frame);
        sender.enqueue_logical_delivery(receiver_db, receiver_node, frame);
        pending = sender.pending_logical_deliveries(receiver_db, receiver_node);
        MDBXC_TEST_ASSERT(pending.size() == 2u);
        MDBXC_TEST_ASSERT(receiver.apply_ordered_logical_delivery_envelope(
            pending[0]).ok);
        MDBXC_TEST_ASSERT(receiver.apply_ordered_logical_delivery_envelope(
            pending[1]).ok);
        MDBXC_TEST_ASSERT(apply_calls == 2);
        MDBXC_TEST_ASSERT(sender.logical_delivery_known_tail(receiver_db, receiver_node) == 2u);
    }
    sender_conn->disconnect();
    sender_conn.reset();
    sender_conn = mdbxc::Connection::create(sender_cfg);

    {
        mdbxc::sync::SyncEngine restarted_sender(sender_conn);
        restarted_sender.initialize_local_identity(sender_node, sender_db);
        mdbxc::sync::DirectLogicalDeliveryPeer peer(receiver);
        const mdbxc::sync::LogicalDeliveryDispatchResult dispatched =
            restarted_sender.deliver_pending_logical_deliveries(
                peer, receiver_db, receiver_node, 1u);
        MDBXC_TEST_ASSERT(dispatched.ok);
        MDBXC_TEST_ASSERT(dispatched.delivered == 1u);
        MDBXC_TEST_ASSERT(dispatched.acknowledged_through == 2u);
        MDBXC_TEST_ASSERT(
            restarted_sender.logical_delivery_acknowledged_through(receiver_db, receiver_node) ==
            2u);
        MDBXC_TEST_ASSERT(
            restarted_sender.pending_logical_deliveries(receiver_db, receiver_node).empty());
        MDBXC_TEST_ASSERT(apply_calls == 2);
    }

    sender_conn->disconnect();
    receiver_conn->disconnect();
    cleanup(sender_path);
    cleanup(receiver_path);
}

void test_failed_replay_preserves_cause_and_pending_prefix() {
    using mdbxc::sync::LogicalDeliveryEnvelopeCodec;
    using mdbxc::sync::SyncEngine;
    const auto origin = make_node(0x43);
    const auto receiver = make_node(0x44);
    const auto db = make_node(0x45);
    const std::string schema = "app.failed_replay";
    mdbxc::Config source;
    source.pathname = "failed_replay_sender.mdbx";
    source.no_subdir = true;
    source.max_dbs = 24;
    mdbxc::Config target = source;
    target.pathname = "failed_replay_receiver.mdbx";
    cleanup(source.pathname);
    cleanup(target.pathname);

    std::vector<std::vector<std::uint8_t>> original;
    int calls = 0;
    // Test both kinds of refusal before and after reopening both sides:
    // a matching delivery key with different bytes, then a pruned marker.
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        auto sender_conn = mdbxc::Connection::create(source);
        auto receiver_conn = mdbxc::Connection::create(target);
        SyncEngine sender(sender_conn);
        SyncEngine replica(receiver_conn);
        sender.initialize_local_identity(origin, db);
        replica.initialize_local_identity(receiver, db);
        if (attempt == 0) replica.register_logical_schema(schema, make_record("events"));
        mdbxc::KeyValueTable<int, std::string> table(receiver_conn, "events");
        CountingDeliveryLogicalAdapter adapter(table, schema, calls);
        replica.register_logical_adapter(adapter);
        if (attempt == 0) {
            for (std::uint8_t i = 1u; i <= 2u; ++i) {
                auto incoming = sender.enqueue_logical_delivery(
                    db, receiver, make_outbox_test_frame(schema, i));
                original.push_back(LogicalDeliveryEnvelopeCodec::encode(incoming));
                if (i == 1u) incoming.frame.changes[0].payload[0] = 0x7Fu;
                MDBXC_TEST_ASSERT(replica.apply_ordered_logical_delivery_envelope(incoming).ok);
            }
        }
        if (attempt == 2) {
            MDBXC_TEST_ASSERT(replica.prune_ordered_logical_delivery_markers(origin) == 2u);
        }
        const auto first = LogicalDeliveryEnvelopeCodec::decode(original.front());
        const auto capabilities = sender.logical_delivery_hello().capabilities;
        const auto rejected = replica.apply_ordered_logical_delivery_envelope(first, &capabilities);
        MDBXC_TEST_ASSERT(!rejected.ok && !rejected.retryable);
        MDBXC_TEST_ASSERT(rejected.acknowledged_through == 0u);
        MDBXC_TEST_ASSERT(rejected.error.find(attempt < 2 ? "identity conflict" : "missing")
                          != std::string::npos);
        mdbxc::sync::DirectLogicalDeliveryPeer peer(replica);
        const auto dispatch = sender.deliver_pending_logical_deliveries(peer, db, receiver, 1u);
        MDBXC_TEST_ASSERT(!dispatch.ok && !dispatch.retryable && dispatch.delivered == 0u);
        MDBXC_TEST_ASSERT(dispatch.error == rejected.error);
        MDBXC_TEST_ASSERT(sender.logical_delivery_acknowledged_through(db, receiver) == 0u);
        MDBXC_TEST_ASSERT(sender.logical_delivery_known_tail(db, receiver) == 2u);
        const auto pending = sender.pending_logical_deliveries(db, receiver);
        MDBXC_TEST_ASSERT(pending.size() == original.size());
        for (std::size_t i = 0; i < pending.size(); ++i) {
            MDBXC_TEST_ASSERT(LogicalDeliveryEnvelopeCodec::encode(pending[i]) == original[i]);
        }
        MDBXC_TEST_ASSERT(calls == 2 && table.at(90) == "2");
        auto read = receiver_conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::LogicalDeliveryOrderStore order(receiver_conn->env_handle());
        MDBXC_TEST_ASSERT(order.last_applied(read.handle(), origin) == 2u);
    }
    cleanup(source.pathname);
    cleanup(target.pathname);
}

void test_ordered_logical_delivery_loopback_cleans_outbox() {
    const std::string path = "test_ordered_logical_loopback.mdbx";
    const std::string dbi_name = "ordered_logical_loopback";
    const std::string schema_id = "app.ordered_logical_loopback.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId node = make_node(0xB1);
    const mdbxc::sync::DbId local_db = make_node(0xC1);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(node, local_db);
    engine.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    IntStringAdapter adapter(table, schema_id);
    {
        std::unique_ptr<IntStringAdapter::LogicalCaptureSession> session =
            adapter.begin_capture_session();
        session->insert_or_assign(11, "eleven");
        const mdbxc::sync::LogicalDeliveryEnvelope envelope =
            session->commit_to_outbox(engine, local_db, node);
        MDBXC_TEST_ASSERT(envelope.origin_sequence == 1u);
    }

    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(local_db, node).size() == 1u);
    mdbxc::sync::DirectLogicalDeliveryPeer peer(engine);
    const mdbxc::sync::LogicalDeliveryDispatchResult dispatched =
        engine.deliver_pending_logical_deliveries(peer, local_db, node);
    MDBXC_TEST_ASSERT(dispatched.ok);
    MDBXC_TEST_ASSERT(dispatched.delivered == 1u);
    MDBXC_TEST_ASSERT(dispatched.acknowledged_through == 1u);
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(local_db, node).empty());
    const std::pair<bool, std::string> found = table.find_compat(11);
    MDBXC_TEST_ASSERT(found.first);
    MDBXC_TEST_ASSERT(found.second == "eleven");

    conn->disconnect();
    cleanup(path);
}

void test_ordered_logical_delivery_dispatch_rejects_invalid_acknowledgements() {
    const std::string path = "test_ordered_logical_invalid_ack.mdbx";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId sender_node = make_node(0x71);
    const mdbxc::sync::NodeId peer_node = make_node(0x81);
    const mdbxc::sync::DbId sender_db = make_node(0x91);
    const mdbxc::sync::DbId destination = make_node(0xA1);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(sender_node, sender_db);
    engine.enqueue_logical_delivery(
        destination, peer_node, make_outbox_test_frame("app.invalid_ack", 1u));

    const InvalidLogicalDeliveryPeer::Mode modes[] = {
        InvalidLogicalDeliveryPeer::FailedCurrentDelivery,
        InvalidLogicalDeliveryPeer::SuccessfulRetryableDelivery,
        InvalidLogicalDeliveryPeer::WrongDestination,
        InvalidLogicalDeliveryPeer::WrongReceiver,
        InvalidLogicalDeliveryPeer::WrongOrigin,
        InvalidLogicalDeliveryPeer::AckBeyondDelivery
    };
    for (std::size_t i = 0u;
         i < sizeof(modes) / sizeof(modes[0]); ++i) {
        InvalidLogicalDeliveryPeer peer(peer_node, destination, modes[i]);
        const mdbxc::sync::LogicalDeliveryDispatchResult result =
            engine.deliver_pending_logical_deliveries(peer, destination,
                                                      peer_node);
        MDBXC_TEST_ASSERT(!result.ok);
        MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(destination, peer_node).size() ==
                          1u);
        MDBXC_TEST_ASSERT(
            engine.logical_delivery_acknowledged_through(destination, peer_node) == 0u);
    }

    conn->disconnect();
    cleanup(path);
}

void test_logical_outbox_rejects_entries_above_default_codec_bounds() {
    const std::string path = "test_logical_outbox_default_bounds.mdbx";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId local_node = make_node(0x92);
    const mdbxc::sync::DbId local_db = make_node(0xA2);
    const mdbxc::sync::DbId destination = make_node(0xB2);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(local_node, local_db);

    mdbxc::sync::CodecBounds narrower_bounds;
    narrower_bounds.max_logical_schema_id_len = 64u;
    const mdbxc::sync::LogicalDeliveryEnvelope accepted =
        engine.enqueue_logical_delivery(
            destination, destination,
            make_outbox_test_frame(std::string(64u, 'a'), 1u),
            &narrower_bounds);
    MDBXC_TEST_ASSERT(accepted.origin_sequence == 1u);
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(
        destination, destination).size() == 1u);

    mdbxc::sync::CodecBounds broader_bounds;
    ++broader_bounds.max_logical_schema_id_len;
    bool default_bound_rejected = false;
    try {
        engine.enqueue_logical_delivery(
            destination, destination,
            make_outbox_test_frame(
                std::string(broader_bounds.max_logical_schema_id_len, 'b'),
                2u),
            &broader_bounds);
    } catch (const std::length_error&) {
        default_bound_rejected = true;
    }
    MDBXC_TEST_ASSERT(default_bound_rejected);
    MDBXC_TEST_ASSERT(engine.logical_delivery_known_tail(
        destination, destination) == 1u);
    MDBXC_TEST_ASSERT(engine.pending_logical_deliveries(
        destination, destination).size() == 1u);

    conn->disconnect();
    cleanup(path);
}

void test_ordered_logical_delivery_rejects_fresh_receiver_route_gap() {
    const std::string source_path = "test_logical_receiver_route_source.mdbx";
    const std::string receiver_b_path = "test_logical_receiver_route_b.mdbx";
    const std::string receiver_c_path = "test_logical_receiver_route_c.mdbx";
    cleanup(source_path);
    cleanup(receiver_b_path);
    cleanup(receiver_c_path);

    mdbxc::Config source_cfg;
    source_cfg.pathname = source_path;
    source_cfg.max_dbs = 20;
    source_cfg.no_subdir = true;
    mdbxc::Config receiver_b_cfg = source_cfg;
    receiver_b_cfg.pathname = receiver_b_path;
    mdbxc::Config receiver_c_cfg = source_cfg;
    receiver_c_cfg.pathname = receiver_c_path;

    const mdbxc::sync::NodeId source_node = make_node(0xA1);
    const mdbxc::sync::NodeId receiver_b_node = make_node(0xB1);
    const mdbxc::sync::NodeId receiver_c_node = make_node(0xC1);
    const mdbxc::sync::DbId replication_db = make_node(0xD1);
    std::shared_ptr<mdbxc::Connection> source_conn =
        mdbxc::Connection::create(source_cfg);
    std::shared_ptr<mdbxc::Connection> receiver_b_conn =
        mdbxc::Connection::create(receiver_b_cfg);
    std::shared_ptr<mdbxc::Connection> receiver_c_conn =
        mdbxc::Connection::create(receiver_c_cfg);
    mdbxc::sync::SyncEngine source(source_conn);
    mdbxc::sync::SyncEngine receiver_b(receiver_b_conn);
    mdbxc::sync::SyncEngine receiver_c(receiver_c_conn);
    source.initialize_local_identity(source_node, replication_db);
    receiver_b.initialize_local_identity(receiver_b_node, replication_db);
    receiver_c.initialize_local_identity(receiver_c_node, replication_db);

    const mdbxc::sync::LogicalChangeFrame frame;
    const mdbxc::sync::LogicalDeliveryEnvelope first =
        source.enqueue_logical_delivery(replication_db, receiver_b_node, frame);
    const mdbxc::sync::LogicalDeliveryEnvelope second =
        source.enqueue_logical_delivery(replication_db, receiver_c_node, frame);
    MDBXC_TEST_ASSERT(first.origin_sequence == 1u);
    MDBXC_TEST_ASSERT(second.origin_sequence == 2u);
    MDBXC_TEST_ASSERT(source.logical_delivery_known_tail(
        replication_db, receiver_b_node) == 1u);
    MDBXC_TEST_ASSERT(source.logical_delivery_known_tail(
        replication_db, receiver_c_node) == 2u);

    mdbxc::sync::DirectLogicalDeliveryPeer peer_b(receiver_b);
    const mdbxc::sync::LogicalDeliveryDispatchResult delivered_b =
        source.deliver_pending_logical_deliveries(
            peer_b, replication_db, receiver_b_node);
    MDBXC_TEST_ASSERT(delivered_b.ok);
    MDBXC_TEST_ASSERT(delivered_b.delivered == 1u);
    MDBXC_TEST_ASSERT(source.pending_logical_deliveries(
        replication_db, receiver_b_node).empty());
    MDBXC_TEST_ASSERT(source.pending_logical_deliveries(
        replication_db, receiver_c_node).size() == 1u);

    mdbxc::sync::DirectLogicalDeliveryPeer peer_c(receiver_c);
    const mdbxc::sync::LogicalDeliveryDispatchResult delivered_c =
        source.deliver_pending_logical_deliveries(
            peer_c, replication_db, receiver_c_node);
    MDBXC_TEST_ASSERT(!delivered_c.ok);
    MDBXC_TEST_ASSERT(delivered_c.retryable);
    MDBXC_TEST_ASSERT(delivered_c.delivered == 0u);
    MDBXC_TEST_ASSERT(source.pending_logical_deliveries(
        replication_db, receiver_c_node).size() == 1u);

    source_conn->disconnect();
    receiver_b_conn->disconnect();
    receiver_c_conn->disconnect();
    cleanup(source_path);
    cleanup(receiver_b_path);
    cleanup(receiver_c_path);
}

void test_ordered_logical_delivery_request_rejects_wrong_receiver_before_apply() {
    const std::string path = "test_ordered_logical_wrong_receiver.mdbx";
    const std::string dbi_name = "ordered_logical_wrong_receiver";
    const std::string schema_id = "app.ordered_logical_wrong_receiver.v1";
    cleanup(path);

    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 20;
    cfg.no_subdir = true;
    std::shared_ptr<mdbxc::Connection> conn = mdbxc::Connection::create(cfg);

    const mdbxc::sync::NodeId origin_node = make_node(0xA3);
    const mdbxc::sync::NodeId requested_receiver = make_node(0xB3);
    const mdbxc::sync::NodeId actual_receiver = make_node(0xC3);
    const mdbxc::sync::DbId replication_db = make_node(0xD3);
    mdbxc::sync::SyncEngine receiver(conn);
    receiver.initialize_local_identity(actual_receiver, replication_db);
    receiver.register_logical_schema(schema_id, make_record(dbi_name));

    mdbxc::KeyValueTable<int, std::string> table(conn, dbi_name);
    int apply_calls = 0;
    CountingDeliveryLogicalAdapter adapter(table, schema_id, apply_calls);
    receiver.register_logical_adapter(adapter);

    mdbxc::sync::LogicalSchemaRef ref;
    ref.schema_id = schema_id;
    ref.kind = mdbxc::sync::LogicalTableKind::KeyValue;
    ref.schema_version = 1u;
    mdbxc::sync::LogicalDeliveryRequest request;
    request.receiver_node_id = requested_receiver;
    request.envelope.destination_db_uuid = replication_db;
    request.envelope.origin_node_id = origin_node;
    request.envelope.origin_sequence = 1u;
    request.envelope.frame_id = "wrong-receiver";
    request.envelope.frame.changes.push_back(mdbxc::sync::LogicalChange(
        ref, 1u, 0u, std::vector<std::uint8_t>()));

    const mdbxc::sync::LogicalDeliveryAcknowledgement acknowledgement =
        receiver.apply_ordered_logical_delivery_request(request);
    MDBXC_TEST_ASSERT(!acknowledgement.ok);
    MDBXC_TEST_ASSERT(!acknowledgement.retryable);
    MDBXC_TEST_ASSERT(acknowledgement.destination_db_uuid == replication_db);
    MDBXC_TEST_ASSERT(acknowledgement.receiver_node_id == actual_receiver);
    MDBXC_TEST_ASSERT(acknowledgement.origin_node_id == origin_node);
    MDBXC_TEST_ASSERT(acknowledgement.acknowledged_through == 0u);
    MDBXC_TEST_ASSERT(apply_calls == 0);
    MDBXC_TEST_ASSERT(!table.find_compat(1).first);
    {
        mdbxc::Transaction txn =
            conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        mdbxc::sync::LogicalDeliveryOrderStore order(conn->env_handle());
        MDBXC_TEST_ASSERT(order.last_applied(txn.handle(), origin_node) == 0u);
    }

    conn->disconnect();
    cleanup(path);
}

} // namespace

int main() {
    test_blob_payload_helper_preserves_wire_layout();
    test_key_value_logical_adapter_applies_basic_ops();
    test_key_value_logical_adapter_applies_through_sync_engine();
    test_key_table_logical_adapter_applies_through_sync_engine();
    test_key_table_logical_adapter_rejects_malformed_payload();
    test_logical_adapter_can_require_ordered_delivery();
    test_ordered_logical_delivery_origin_binding_survives_reopen();
    test_ordered_logical_delivery_exact_retry_survives_reopen_without_adapter();
    test_ordered_logical_delivery_exact_retry_survives_origin_migration();
    test_key_ordered_multi_value_logical_adapter_requires_schema_v1();
    test_key_ordered_multi_value_logical_adapter_replays_append_history();
    test_key_ordered_multi_value_logical_capture_commits_to_outbox();
    test_key_ordered_multi_value_logical_capture_delivers_and_replays();
    test_key_ordered_multi_value_logical_capture_rejects_wrong_origin();
    test_key_ordered_multi_value_logical_capture_rolls_back_outbox_failure();
    test_key_ordered_multi_value_logical_adapter_rejects_malformed_payloads();
    test_key_ordered_multi_value_logical_capture_discards_destructor_rollback();
    test_key_ordered_multi_value_logical_capture_rolls_back_precommit_failure();
    test_key_ordered_multi_value_logical_capture_rejects_invalid_marker();
    test_key_multi_value_logical_adapter_applies_multiset_operations();
    test_key_multi_value_logical_adapter_rejects_invalid_payload();
    test_key_multi_value_logical_capture_session_commits_typed_writes();
    test_key_multi_value_logical_capture_session_reconciles_multiplicity();
    test_key_multi_value_logical_capture_session_appends_and_erases_bounded_range();
    test_key_multi_value_logical_range_bound_rolls_back_before_mutation();
    test_key_multi_value_logical_range_boundaries_and_schema_rejection();
    test_key_multi_value_logical_reconcile_rolls_back_late_codec_failure();
    test_key_multi_value_logical_capture_session_commits_to_outbox();
    test_key_multi_value_logical_capture_session_rolls_back_on_outbox_failure();
    test_key_multi_value_logical_capture_session_rolls_back_partial_erase();
    test_key_multi_value_logical_frame_replicates_capture_session();
    test_key_table_logical_capture_session_commits_typed_local_writes();
    test_key_table_logical_capture_session_rolls_back_when_outbox_fails();
    test_key_table_logical_frame_replicates_capture_session();
    test_key_value_logical_adapter_engine_rejects_unknown_schema();
    test_key_value_logical_engine_rejects_missing_schema_marker();
    test_key_value_logical_engine_rejects_stale_schema_marker();
    test_key_value_logical_engine_rejects_marker_dbi_mismatch();
    test_key_value_logical_engine_accepts_multi_dbi_adapter_with_primary_contract();
    test_key_value_logical_engine_rejects_multi_dbi_primary_mismatch();
    test_key_value_logical_engine_accepts_legacy_single_dbi_default_primary();
    test_key_value_logical_engine_rejects_legacy_multi_dbi_without_primary();
    test_key_value_logical_engine_rejects_explicit_empty_primary();
    test_key_value_logical_engine_rejects_primary_missing_from_affected();
    test_key_value_logical_engine_rejects_duplicate_affected_dbis();
    test_key_value_logical_engine_suppresses_generic_raw_capture();
    test_key_value_logical_capture_session_commits_typed_local_writes();
    test_key_value_logical_capture_session_commits_to_outbox_atomically();
    test_key_value_logical_capture_session_rolls_back_when_outbox_fails();
    test_key_value_logical_frame_replicates_capture_session();
    test_key_value_logical_frame_rejects_malformed_bytes_before_apply();
    test_key_value_logical_frame_reports_apply_stage_exception();
    test_key_value_logical_delivery_envelope_deduplicates_after_reopen();
    test_key_value_logical_delivery_envelope_rejects_wrong_destination();
    test_key_value_logical_delivery_envelope_rejects_identity_collision();
    test_key_value_logical_delivery_marker_rolls_back_after_apply_failure();
    test_key_value_logical_delivery_envelope_skips_self_origin();
    test_key_value_logical_delivery_prunes_markers_behind_watermark();
    test_logical_delivery_store_reads_legacy_layout_without_watermarks();
    test_logical_delivery_store_reopens_watermark_after_aborted_create();
    test_key_value_logical_delivery_envelope_accepts_long_frame_id();
    test_key_value_logical_delivery_envelope_keeps_custom_bounds();
    test_key_value_logical_delivery_object_api_rejects_frame_id_bound();
    test_key_value_logical_delivery_store_rejects_frame_id_bound();
    test_key_value_logical_delivery_store_lists_markers();
    test_key_value_logical_delivery_store_rejects_bad_marker_keys();
    test_logical_delivery_order_status_helper();
    test_key_value_logical_capture_session_discards_rollback();
    test_key_value_logical_capture_session_requires_schema_marker();
    test_key_value_logical_capture_session_rejects_stale_marker();
    test_key_value_logical_capture_session_rejects_dbi_marker_mismatch();
    test_key_value_logical_capture_session_erases_output_on_commit_failure();
    test_key_value_logical_capture_session_captures_clear();
    test_key_value_logical_capture_session_fails_before_mutation();
    test_key_value_logical_adapter_rejects_malformed_payload();
    test_key_value_logical_adapter_uses_stable_payload();
    test_key_value_logical_adapter_decodes_literal_little_endian_payload();
    test_key_value_logical_apply_does_not_recapture_incoming_change();
    test_logical_outbox_persists_ordered_destination_streams();
    test_key_multi_value_automatic_capture_uses_receiver_neutral_journal();
    test_key_multi_value_automatic_capture_supports_manual_transactions();
    test_key_multi_value_automatic_capture_destroys_outside_connection_lock();
    test_key_multi_value_automatic_capture_rolls_back_codec_failure();
    test_key_multi_value_automatic_capture_rejects_public_suppression();
    test_key_multi_value_automatic_capture_rejects_legacy_session();
    test_key_multi_value_automatic_capture_rejects_direct_logical_apply();
    test_key_multi_value_automatic_capture_requires_rebind_after_reconnect();
    test_key_multi_value_automatic_capture_does_not_cross_reconnect_environments();
    test_key_ordered_multi_value_automatic_capture_uses_receiver_neutral_journal();
    test_key_ordered_multi_value_automatic_capture_rejects_non_authority();
    test_logical_journal_separates_capture_from_routing();
    test_logical_journal_is_lazy_for_raw_sync_capacity();
    test_logical_journal_rejects_legacy_outbox_state();
    test_logical_journal_hot_append_uses_layout_marker();
    test_logical_outbox_rejects_entries_above_default_codec_bounds();
    test_logical_outbox_acknowledgement_accepts_recovered_sparse_route();
    test_logical_outbox_acknowledgement_missing_tail_preserves_caller_transaction();
    test_ordered_logical_delivery_enforces_receiver_frontier();
    test_ordered_logical_delivery_dispatch_cleans_outbox_and_markers();
    test_cumulative_logical_delivery_acknowledgement_recovers_after_restart();
    test_failed_replay_preserves_cause_and_pending_prefix();
    test_ordered_logical_delivery_loopback_cleans_outbox();
    test_ordered_logical_delivery_dispatch_rejects_invalid_acknowledgements();
    test_ordered_logical_delivery_rejects_fresh_receiver_route_gap();
    test_ordered_logical_delivery_request_rejects_wrong_receiver_before_apply();
    return 0;
}
