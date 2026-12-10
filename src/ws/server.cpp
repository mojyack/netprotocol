#include <coop/task-handle.hpp>
#include <coop/thread.hpp>

#include "macros/coop-assert.hpp"
#include "server.hpp"

namespace net::ws {
namespace {
struct WebSocketClientData : ClientData {
    ::ws::server::Client* client;
};

struct SessionDataInitializer : ::ws::server::SessionDataInitializer {
    WebSocketServerBackend* self;
    std::thread::id         main_thread_id;

    auto alloc(::ws::server::Client* client) -> void* override {
        const auto ptr = new WebSocketClientData();
        ptr->client    = client;
        self->injector->inject_task([this, ptr]() -> coop::Async<void> {
            co_await self->alloc_client(*ptr);
        }());
        return ptr;
    }

    auto free(void* const vptr) -> void override {
        const auto ptr = (WebSocketClientData*)vptr;
        if(std::this_thread::get_id() == main_thread_id) {
            // called from lws_context_destroy() in shutdown()
            self->closed_clients.push_back(ptr->data);
            delete ptr;
        } else {
            self->injector->inject_task([this, ptr]() -> coop::Async<void> {
                co_await self->free_client(ptr->data);
                delete ptr;
            }());
        }
    }
};
} // namespace

auto WebSocketServerBackend::task_main() -> coop::Async<void> {
    auto thread = coop::Thread();
    while(context.state == ::ws::server::State::Connected) {
        co_await thread.run([this] { context.process(); });
    }
}

auto WebSocketServerBackend::shutdown() -> coop::Async<bool> {
    if(context.state == ::ws::server::State::Connected) {
        context.shutdown();
    }
    // wait for the worker thread to leave lws_service() before destroying the context.
    // lws_context_destroy() called during service defers the destruction and leaks the context.
    co_await task.join();
    context.context.reset();
    for(const auto data : std::exchange(closed_clients, {})) {
        co_await free_client(data);
    }
    co_return true;
}

auto WebSocketServerBackend::disconnect(const ClientData& client) -> coop::Async<bool> {
    auto& wsc = *std::bit_cast<WebSocketClientData*>(&client);
    context.disconnect(wsc.client);
    co_return true;
}

auto WebSocketServerBackend::send(const ClientData& client, PrependableBuffer data) -> coop::Async<bool> {
    auto& wsc = *std::bit_cast<WebSocketClientData*>(&client);
    coop_ensure(context.send(wsc.client, std::move(data)));
    co_return true;
}

auto WebSocketServerBackend::start(const ::ws::server::ContextParams& params, coop::TaskInjector& injector) -> coop::Async<bool> {
    this->injector  = &injector;
    context.handler = [this, &injector](::ws::server::Client* client, PrependableBuffer payload) -> void {
        auto& session = *std::bit_cast<WebSocketClientData*>(::ws::server::client_to_userdata(client));
        injector.inject_task([this, &session, &payload]() -> coop::Async<void> {
            co_await on_received(session, std::move(payload));
        }());
    };
    {
        const auto initer      = new SessionDataInitializer();
        initer->self           = this;
        initer->main_thread_id = std::this_thread::get_id();
        context.session_data_initer.reset(initer);
    }
    coop_ensure(context.init(params));

    (co_await coop::reveal_runner())->push_task(task_main(), &task);

    co_return true;
}

WebSocketServerBackend::~WebSocketServerBackend() {
    ASSERT(task.task == nullptr, "shutdown() must be called before destruction");
}
} // namespace net::ws
