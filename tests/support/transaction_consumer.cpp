#include <mdbx_containers.hpp>

// A second translation unit using the umbrella header, not a second module.
mdbxc::Transaction activate_from_consumer(const std::shared_ptr<mdbxc::Connection>& connection) {
    return connection->transaction(mdbxc::TransactionMode::READ_ONLY);
}

bool check_from_consumer(const mdbxc::Connection& connection, const mdbxc::Transaction& txn,
                         mdbxc::TransactionActivationId expected) {
    return connection.owns_active_transaction(txn) && txn.is_active(expected);
}
