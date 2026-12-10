#include <coop/exit-hook.hpp>
#include <coop/io.hpp>
#include <coop/promise.hpp>
#include <coop/task-handle.hpp>

#if defined(_WIN32)
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include "../macros/coop-assert.hpp"
#include "macro.hpp"
#include "server.hpp"

namespace net::sock {
using SizeType = uint16_t;

auto SocketServerBackend::task_main() -> coop::Async<void> {
    auto& runner = *co_await coop::reveal_runner();

loop:
    coop_ensure(!(co_await coop::wait_for_file(sock.fd, true, false)).error);

    auto client_addr     = sockaddr_storage();
    auto client_addr_len = socklen_t(sizeof(client_addr));
    auto client          = sock::Socket(::accept(sock.fd, (sockaddr*)&client_addr, &client_addr_len));
    if(!client.is_valid()) {
        WARN("invalid client");
        goto loop;
    }

    auto iter  = client_data.emplace(client_data.end(), SocketClientData{});
    iter->sock = std::move(client);
    co_await alloc_client(*iter);
    runner.push_task(client_main(iter), &iter->task);

    goto loop;
}

auto SocketServerBackend::client_main(decltype(client_data)::iterator iter) -> coop::Async<void> {
    co_await coop::on_exit(release_client(iter));

    coop_ensure(post_accept(iter->sock));

    while(!iter->finish) {
#define error_act co_return
        auto size = SizeType();
        sock_ensure(co_await iter->sock.read(&size, sizeof(size)));
        auto buf = PrependableBuffer();
        sock_ensure(co_await iter->sock.read(buf.enlarge(size).data(), size));
        co_await on_received(*iter, std::move(buf));
#undef error_act
    }
}

auto SocketServerBackend::post_accept(Socket& /*client*/) -> bool {
    return true;
}

auto SocketServerBackend::release_client(const decltype(client_data)::iterator iter) -> coop::Async<void> {
    co_await free_client(iter->data);
    iter->task.dissociate();
    client_data.erase(iter);
}

auto SocketServerBackend::shutdown() -> coop::Async<bool> {
    task.cancel();
    for(auto& client : client_data) {
        client.task.cancel();
    }
    // wait for the exit hooks of client_main()
    while(!client_data.empty()) {
        auto& client = client_data.front();
        if(client.task.task != nullptr) {
            co_await client.task.join();
        } else {
            // client_main() was cancelled before it registered the exit hook
            co_await release_client(client_data.begin());
        }
    }
    co_return true;
}

auto SocketServerBackend::disconnect(const ClientData& client) -> coop::Async<bool> {
    auto& tcpc   = *std::bit_cast<SocketClientData*>(&client);
    auto& handle = tcpc.task;
    if(handle.task != nullptr && handle.task->suspend_reason.index() == coop::by_io_index) {
        handle.cancel();
    } else {
        tcpc.finish = true;
    }
    co_return true;
}

auto SocketServerBackend::send(const ClientData& client, PrependableBuffer data) -> coop::Async<bool> {
#define error_act co_return false
    const auto size = SizeType(data.size());
    coop_ensure(data.size() == size, "data too large {}", data.size());
    const auto header = data.enlarge_forward(sizeof(size));
    std::memcpy(header.data(), &size, sizeof(size));
    const auto body = data.body();
    auto&      sock = std::bit_cast<SocketClientData*>(&client)->sock;
    sock_ensure(co_await sock.write(body.data(), body.size()), false);
    co_return true;
#undef error_act
}

SocketServerBackend::~SocketServerBackend() {
    ASSERT(task.task == nullptr && client_data.empty(), "shutdown() must be called before destruction");
}
} // namespace net::sock
