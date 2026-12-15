#pragma once
#ifndef MDBX_CONTAINERS_HEADER_COMMON_MDBX_EXCEPTION_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_COMMON_MDBX_EXCEPTION_HPP_INCLUDED

/// \file MdbxException.hpp
/// \brief Defines a specific exception for MDBX-related errors.

#include <stdexcept>
#include <string>
#include <mdbx.h>

namespace mdbxc {

    /// Coarse storage outcome for callers that do not consume native error codes.
    enum class StorageFailure { Capacity, Corrupt, Incompatible, Other };

    /// \class MdbxException
    /// \ingroup mdbxc_core
    /// \brief Represents a specific exception for MDBX-related errors.
    ///
    /// This exception is used to handle errors that occur during MDBX operations.
    /// It extends `std::runtime_error` and adds support for storing an MDBX-specific error code.
    class MdbxException : public std::runtime_error {
    public:
        /// \brief Constructs a new MdbxException with the given message and error code.
        /// \param message The error message describing the exception.
        /// \param error_code The MDBX error code associated with this exception (default: -1).
        explicit MdbxException(const std::string& message, int error_code = -1)
            : std::runtime_error("MDBXC error: " + message), m_error_code(error_code) {}

        /// \brief Returns the MDBX error code associated with this exception.
        /// \return The MDBX error code.
        int error_code() const noexcept {
            return m_error_code;
        }

        /// Preserve error_code() for detailed diagnostics.
        StorageFailure failure() const noexcept {
            switch (m_error_code) {
            case MDBX_MAP_FULL:
            case MDBX_TXN_FULL:
            case MDBX_DBS_FULL:
                return StorageFailure::Capacity;
            case MDBX_CORRUPTED:
            case MDBX_PAGE_NOTFOUND:
            case MDBX_INVALID:
                return StorageFailure::Corrupt;
            case MDBX_INCOMPATIBLE:
            case MDBX_VERSION_MISMATCH:
                return StorageFailure::Incompatible;
            default:
                return StorageFailure::Other;
            }
        }

    private:
        int m_error_code; ///< The MDBX error code associated with the exception.
    };

} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_COMMON_MDBX_EXCEPTION_HPP_INCLUDED
