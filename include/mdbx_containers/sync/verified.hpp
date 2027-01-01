#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_HPP_INCLUDED

/// \file verified.hpp
/// \brief Experimental, dedicated single-partition Ordered endpoint.
/// \details Deliberately separate from sync.hpp and existing peer protocols.
/// See the [MXVO authority and recovery contract](../../../guides/sync-v0.1-readiness.md#mxvo).
/// Include \c mdbx_containers/sync/adapters.hpp separately for the full adapter API.
#include "config.hpp"

#if MDBXC_SYNC_ENABLED
#include <chrono>
#include <functional>
#include <map>
#ifndef _WIN32
#include <fcntl.h>
#endif
// Node owns only a string map and an append-only event table. Supply their
// adapter prerequisites here without importing unrelated tables or vector APIs.
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/KeyOrderedMultiValueTable.hpp>
#include "engine.hpp"
#include "logical/adapters/detail/blob_payload.hpp"
#include "logical/adapters/detail/captured_logical_transaction.hpp"
#include "logical/adapters/KeyValueTableLogicalAdapter.hpp"
#include "logical/adapters/KeyOrderedMultiValueTableLogicalAdapter.hpp"
#include "verified/Contract.hpp"
#include "verified/Message.hpp"
#include "verified/Node.hpp"
#include "verified/Worker.hpp"
#endif

#endif // MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_HPP_INCLUDED
