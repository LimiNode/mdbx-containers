#pragma once
#ifndef MDBX_CONTAINERS_HEADER_EXAMPLES_EXAMPLE_DATABASES_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_EXAMPLES_EXAMPLE_DATABASES_HPP_INCLUDED

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace example {

    // Only a successful exclusive mkdir grants ownership. Never accept a path
    // from the command line here, and never recursively erase a directory.
    class Databases {
    public:
        Databases() {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            for (unsigned attempt = 0; attempt < 64; ++attempt) {
                m_dir = "mdbxc-demo-" + std::to_string(stamp) + "-" + std::to_string(attempt);
                m_first = m_dir + "/A.mdbx";
                m_second = m_dir + "/B.mdbx";
                m_first_lock = m_first + "-lck";
                m_second_lock = m_second + "-lck";
#ifdef _WIN32
                const int result = _mkdir(m_dir.c_str());
#else
                const int result = ::mkdir(m_dir.c_str(), 0700);
#endif
                if (!result) return;
                if (errno != EEXIST) break;
            }
            throw std::runtime_error("cannot reserve a new example directory");
        }

        Databases(const Databases&) = delete;
        Databases& operator=(const Databases&) = delete;

        const std::string& first() const { return m_first; }
        const std::string& second() const { return m_second; }

        ~Databases() {
            for (const auto* path : {&m_first, &m_second, &m_first_lock, &m_second_lock})
                if (std::remove(path->c_str()) && errno != ENOENT)
                    std::fprintf(stderr, "cannot remove example file: %s\n", path->c_str());
#ifdef _WIN32
            const int result = _rmdir(m_dir.c_str());
#else
            const int result = ::rmdir(m_dir.c_str());
#endif
            if (result) std::fprintf(stderr, "example directory retained: %s\n", m_dir.c_str());
        }

    private:
        std::string m_dir, m_first, m_second, m_first_lock, m_second_lock;
    };

} // namespace example

#endif // MDBX_CONTAINERS_HEADER_EXAMPLES_EXAMPLE_DATABASES_HPP_INCLUDED
