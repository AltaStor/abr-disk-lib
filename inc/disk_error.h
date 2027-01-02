// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// How the library tells what went wrong, and what else it has to say
//
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Disk
{
    // What kind of failure it is, for a caller to branch on. The message is for a reader.
    enum class ErrorCode {
        NoError = 0,
        IoError,         // the system, the hypervisor or a server failed or refused a call
        InvalidFormat,   // a disk or an export describes itself in a way that makes no sense
        InvalidArgument, // the caller asked for what cannot be: no such kind of path, a disk that is not open
        NotSupported,    // this build, this host or this disk has no such feature
        Cancelled,       // the stop token was stopped, and the call gave up
        ChangeIdRefused, // VMware only: vSphere cannot tell what changed since the change id, and only a full backup helps
    };

    //
    // The result of every call that can fail. A default constructed one is success.
    //
    // It does not convert to bool on purpose: a caller that only looked at a bool would lose the message,
    // and nobody else reports it.
    //
    // All of it is inline, for a program that implements the interfaces without linking the library.
    //
    class [[nodiscard]] Error
    {
    public:
        Error() = default;

        Error(ErrorCode code, std::string message)
            : m_code(code)
            , m_message(std::move(message))
        {}

        // systemCode is errno on Linux, a Win32 error code on Windows and a VixError from the VDDK.
        Error(ErrorCode code, std::string message, uint64_t systemCode)
            : m_code(code)
            , m_message(std::move(message))
            , m_systemCode(systemCode)
        {}

        bool ok() const { return m_code == ErrorCode::NoError; }

        ErrorCode code() const { return m_code; }

        // One line that says what failed and why, with no prefix and no line break at the end.
        const std::string& message() const { return m_message; }

        // What the user can do about it, when the library knows. It may take several lines.
        const std::string& hint() const { return m_hint; }

        // The number the system gave for the failure, when one did.
        std::optional<uint64_t> systemCode() const { return m_systemCode; }

        // The same error with a hint.
        Error withHint(std::string hint) &&
        {
            m_hint = std::move(hint);
            return std::move(*this);
        }

    private:
        ErrorCode m_code = ErrorCode::NoError;
        std::string m_message;
        std::string m_hint;
        std::optional<uint64_t> m_systemCode;
    };

    // What the library says while it works, other than why a call failed.
    enum class MessageLevel {
        Info,    // what it does: the transport it reads over, how far a fixed disk is allocated
        Warning, // the call goes on, but the user should know: a snapshot left behind, no change tracking
    };

    // Gets one line at a time, with no prefix and no line break at the end.
    // Called on the thread that made the call, and with Soap::forwardLibraryLog() on upload threads too,
    // so it has to be thread-safe.
    using MessageSink = std::function<void(MessageLevel level, std::string_view message)>;

    // Where the messages of the whole process go. Without a sink they are dropped: the library itself
    // never writes to the terminal.
    void setMessageSink(MessageSink sink);
}
