/*
 * Copyright (c) 2024, Tim Flynn <trflynn89@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Checked.h>
#include <AK/Time.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Socket.h>
#include <LibIPC/Message.h>
#include <poll.h>
#include <sched.h>

namespace IPC {

using MessageSizeType = u32;

MessageBuffer::MessageBuffer()
{
    m_data.resize(sizeof(MessageSizeType));
}

ErrorOr<void> MessageBuffer::extend_data_capacity(size_t capacity)
{
    TRY(m_data.try_ensure_capacity(m_data.size() + capacity));
    return {};
}

ErrorOr<void> MessageBuffer::append_data(u8 const* values, size_t count)
{
    TRY(m_data.try_append(values, count));
    return {};
}

ErrorOr<void> MessageBuffer::append_file_descriptor(int fd)
{
    auto auto_fd = TRY(adopt_nonnull_ref_or_enomem(new (nothrow) AutoCloseFileDescriptor(fd)));
    TRY(m_fds.try_append(move(auto_fd)));
    return {};
}

ErrorOr<void> MessageBuffer::transfer_message(Core::LocalSocket& socket, bool block_event_loop)
{
    Checked<MessageSizeType> checked_message_size { m_data.size() };
    checked_message_size -= sizeof(MessageSizeType);

    if (checked_message_size.has_overflow())
        return Error::from_string_literal("Message is too large for IPC encoding");

    MessageSizeType const message_size = checked_message_size.value();
    m_data.span().overwrite(0, reinterpret_cast<u8 const*>(&message_size), sizeof(message_size));

    auto raw_fds = Vector<int, 1> {};
    auto num_fds_to_transfer = m_fds.size();
    if (num_fds_to_transfer > 0) {
        raw_fds.ensure_capacity(num_fds_to_transfer);
        for (auto& owned_fd : m_fds) {
            raw_fds.unchecked_append(owned_fd->value());
        }
    }

    ReadonlyBytes bytes_to_write { m_data.span() };
    size_t writes_done = 0;

    // How a message that does not fit the socket buffer is sent.
    // The old loop called EventLoop::pump() whenever the socket was full and gave up after 100 writes, counting the
    // successful ones too. pump() waits for the next event of *this* process, and the socket becoming writable is not
    // one, so an otherwise idle sender (a web worker posting a large result) sat there for seconds per attempt, for
    // minutes in total, and then dropped the connection. Any message needing more than 100 partial writes failed
    // outright. Now: wait for the socket to become writable (briefly, so incoming messages are still serviced in
    // between), with no limit on the number of writes and a time limit only on how long the peer may stay stuck.
    static constexpr i64 max_stalled_milliseconds = 30'000;
    Optional<MonotonicTime> stalled_since;

    while (!bytes_to_write.is_empty()) {
        ErrorOr<ssize_t> maybe_nwritten = 0;
        if (num_fds_to_transfer > 0) {
            maybe_nwritten = socket.send_message(bytes_to_write, 0, raw_fds);
            if (!maybe_nwritten.is_error())
                num_fds_to_transfer = 0;
        } else {
            maybe_nwritten = socket.write_some(bytes_to_write);
        }
        ++writes_done;

        if (maybe_nwritten.is_error()) {
            if (auto error = maybe_nwritten.release_error(); error.is_errno()) {
                // EBUSY: the peer's queue of passed file descriptors is full, which is temporary as well.
                bool const is_temporary = error.code() == EAGAIN || error.code() == EMSGSIZE || error.code() == EBUSY;
                if (is_temporary) {
                    auto now = MonotonicTime::now();
                    if (!stalled_since.has_value())
                        stalled_since = now;
                    if ((now - *stalled_since).to_milliseconds() < max_stalled_milliseconds) {
                        struct pollfd poll_fd = { socket.fd().value_or(-1), POLLOUT, 0 };
                        (void)::poll(&poll_fd, 1, block_event_loop ? 50 : 10);
                        if (!block_event_loop)
                            Core::EventLoop::current().pump(Core::EventLoop::WaitMode::PollForEvents);
                        continue;
                    }
                }

                switch (error.code()) {
                case EPIPE:
                    return Error::from_string_literal("IPC::transfer_message: Disconnected from peer");
                case EAGAIN:
                    return Error::from_string_literal("IPC::transfer_message: Peer buffer overflowed");
                default:
                    return Error::from_syscall("IPC::transfer_message write"sv, -error.code());
                }
            } else {
                return error;
            }
        }

        stalled_since = {};
        bytes_to_write = bytes_to_write.slice(maybe_nwritten.value());
    }

    if (writes_done > 64) {
        dbgln("LibIPC::transfer_message: needed {} writes to send a message of {} bytes", writes_done, m_data.size());
    }

    return {};
}

}
