#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_HPP_INCLUDED

/// \file verified.hpp
/// \brief Experimental, dedicated single-partition Ordered endpoint.
/// \details Deliberately separate from sync.hpp and existing peer protocols.
/// See guides/sync-v0.1-readiness.md for its authority and recovery contract.
#include "config.hpp"

#if MDBXC_SYNC_ENABLED
#include <chrono>
#include <functional>
#include <map>
#ifndef _WIN32
#include <fcntl.h>
#endif
#include "adapters.hpp"
#include "engine.hpp"
#include "verified/Contract.hpp"
#include "verified/Message.hpp"
#include "verified/Node.hpp"
#include "verified/Worker.hpp"
#endif

#endif // MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_HPP_INCLUDED
