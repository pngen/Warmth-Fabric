// Warmth Fabric - regression tests: a worker that disconnects mid-warm settles
// its attempts, and stop() unblocks peers that never registered.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <limits>
#include <thread>
#include "wtest.hpp"
#include "warmth/coordinator.hpp"
#include "warmth/fabric.hpp"
#include "warmth/worker.hpp"
#include "warmth/messages.hpp"
#include "warmth/transport.hpp"

using namespace warmth;
using namespace warmth::proto;

namespace {
// Registers as a worker over framed TCP; true when the HELLO is accepted.
bool hello(net::TcpConnection& c, const Id128& wid, const Id128& boot, std::vector<WarmthObject> observed = {}) {
    Hello h; h.worker = wid; h.boot = boot; h.node = NodeId::derive("node"); h.backend = "cuda";
    h.observed = std::move(observed);
    WireEncoder w; encode_hello(w, h);
    Frame f; f.type = MessageType::HELLO; f.payload = w.done();
    FrameWriter fw(c);
    if (!fw.write(f)) return false;
    FrameReader fr(c);
    Frame reply;
    if (!fr.read(reply) || reply.type != MessageType::HELLO_ACK) return false;
    WireDecoder dec(reply.payload);
    HelloAck ack;
    return decode_hello_ack(dec, ack) && ack.accepted;
}
bool send(net::TcpConnection& c, MessageType type, WireEncoder& w) {
    Frame f; f.type = type; f.payload = w.done();
    return FrameWriter(c).write(f);
}
// Everything sent before the ping has been handled when this returns.
bool round_trip(net::TcpConnection& c) {
    Frame f; f.type = MessageType::PING;
    if (!FrameWriter(c).write(f)) return false;
    FrameReader fr(c);
    Frame r;
    while (fr.read(r)) if (r.type == MessageType::PONG) return true;
    return false;
}
template <typename F> bool eventually(F f) {
    for (int i = 0; i < 1000 && !f(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return f();
}
WarmthObject object_in(const char* name, WarmthState state) {
    WarmthObject o(Id128::derive(name), WarmthCategory::MODEL_WEIGHTS, WorkloadId::derive("wl"), NodeId::derive("node"), "cuda:0", "cuda");
    o.restore_state(state, "test");
    return o;
}
// A running coordinator with its accept thread.
struct Service {
    std::atomic<bool> stop{false};
    Coordinator coord;
    std::thread accept;
    explicit Service(Coordinator::Config cfg = {}) : coord(cfg) {
        net::socket_init();
        CHECK(coord.start());
        accept = std::thread([this] { coord.run_accept_loop(stop); });
    }
    ~Service() { stop.store(true); coord.stop(); accept.join(); }
    net::TcpConnection dial() { return net::connect("127.0.0.1", coord.port()); }
};
WarmthFabric fabric(DecayPolicy decay = {}) {
    WarmthFabric::Config cfg; cfg.workload = WorkloadId::derive("wl"); cfg.node = NodeId::derive("node");
    cfg.policy.decay = decay;
    return WarmthFabric(cfg);
}
const char* const kFile = "wtest_regression.wfbin";
} // namespace

// Saving works, nothing is execution-ready after a recovery, and what a
// recovered fabric saves can be recovered again.
WTEST(recovery_starts_cold_and_can_be_saved_again) {
    WarmthFabric f = fabric();
    const auto warm = f.register_object(WarmthCategory::MODEL_WEIGHTS, "warm");
    CHECK(f.warm(warm));
    CHECK(f.upsert(object_in("hot", WarmthState::HOT)));
    std::string err;
    CHECK(f.save(kFile, &err));
    WarmthFabric g = fabric();
    CHECK(g.recover(kFile, &err));
    CHECK_EQ(g.object_count(), std::size_t{2});
    for (const auto& o : g.objects()) CHECK(!o.execution_ready());
    CHECK(g.warm(warm));
    CHECK(g.save(kFile, &err));
    WarmthFabric h = fabric();
    CHECK(h.recover(kFile, &err));
    CHECK_EQ(h.object_count(), std::size_t{2});
    std::remove(kFile);
}

// A snapshot that could not be read back never replaces the previous one.
WTEST(an_unreadable_snapshot_is_not_saved) {
    Snapshot s;
    s.warmth_generation = WarmthGeneration(1);
    s.policy_generation = s.policy.generation = PolicyGeneration(1);
    s.objects.push_back(object_in("kept", WarmthState::COLD));
    CHECK(save_snapshot_file(kFile, s));
    s.objects[0].set_warmth_generation(WarmthGeneration(9));   // later than the snapshot itself
    CHECK(!save_snapshot_file(kFile, s));
    CHECK(load_snapshot_file(kFile).has_value());
    std::remove(kFile);
}

// A changed dependency generation ends readiness, unless the policy says so.
WTEST(dependency_generation_ends_readiness) {
    for (const bool decays : {true, false}) {
        DecayPolicy d; d.decay_on_dependency_change = decays;
        WarmthFabric f = fabric(d);
        const auto id = f.register_object(WarmthCategory::MODEL_WEIGHTS, "m");
        CHECK(f.warm(id));
        f.bump_dependency_generation();
        CHECK_EQ(f.get(id)->execution_ready(), !decays);
    }
}

// A report alone never makes an object execution-ready, HOT included.
WTEST(a_reported_hot_object_is_not_ready) {
    Service sv;
    auto c = sv.dial();
    CHECK(hello(c, Id128::derive("w"), Id128::derive("b"), {object_in("in_hello", WarmthState::HOT)}));
    ReportPayload rp; rp.boot = Id128::derive("b");
    rp.epoch = sv.coord.epoch().value(); rp.warmth_gen = sv.coord.warmth_generation().value(); rp.dep_gen = sv.coord.dependency_generation().value();
    rp.objects.push_back(object_in("in_report", WarmthState::HOT));
    WireEncoder w; encode_report(w, rp);
    CHECK(send(c, MessageType::REPORT, w));
    CHECK(round_trip(c));
    CHECK_EQ(sv.coord.object_count(), std::size_t{2});
    for (const auto& o : sv.coord.objects()) CHECK(!o.execution_ready());
}

// New generations settle the attempts issued before them, and a connected worker
// completes the ones issued afterwards.
WTEST(warming_goes_on_after_a_generation_change) {
    Service sv;
    const auto wid = Id128::derive("w"), obj = Id128::derive("o");
    {
        auto silent = sv.dial();
        CHECK(hello(silent, wid, Id128::derive("b")));
        for (int i = 0; i < 2; ++i) {
            CHECK(sv.coord.issue_warm(obj, WarmthAction::LOAD_MODEL, &wid));
            if (i == 0) sv.coord.bump_warmth_generation(); else sv.coord.bump_dependency_generation();
            CHECK_EQ(sv.coord.in_flight_attempts(), std::size_t{0});
            CHECK(sv.coord.balanced());
        }
    }
    CHECK(eventually([&] { return sv.coord.registered_workers() == 0; }));
    Worker::Config cfg; cfg.port = sv.coord.port(); cfg.worker_id = wid; cfg.boot = Id128::derive("b2");
    Worker worker(cfg);
    CHECK(worker.connect());
    std::thread t([&] { SyntheticWarmHook hook; worker.run(hook); });
    for (int i = 0; i < 4; ++i) {
        CHECK(sv.coord.issue_warm(obj, WarmthAction::LOAD_MODEL, &wid));
        CHECK(eventually([&] { return sv.coord.in_flight_attempts() == 0; }));
        CHECK(sv.coord.find_object(obj) && sv.coord.find_object(obj)->execution_ready());
        if (i == 0) sv.coord.bump_warmth_generation();
        if (i == 1) { sv.coord.bump_dependency_generation(); CHECK(!sv.coord.find_object(obj)->execution_ready()); }
        if (i == 2) sv.coord.roll_epoch();
    }
    worker.request_shutdown();   // ends run() and the registration
    CHECK(eventually([&] { return sv.coord.registered_workers() == 0; }));
    if (sv.coord.registered_workers() != 0) sv.coord.stop();
    t.join();
}

// The same worker on a new connection: attempts sent over the old one settle,
// and the end of the old one changes nothing.
WTEST(a_reconnected_worker_is_not_lost) {
    Service sv;
    const auto wid = Id128::derive("w"), boot = Id128::derive("b");
    auto first = sv.dial(), second = sv.dial();
    CHECK(hello(first, wid, boot));
    CHECK(sv.coord.issue_warm(Id128::derive("lost"), WarmthAction::LOAD_MODEL, &wid));
    CHECK(hello(second, wid, boot, {object_in("seen", WarmthState::STALE)}));
    CHECK_EQ(sv.coord.in_flight_attempts(), std::size_t{0});
    CHECK(!hello(second, Id128::derive("another"), boot));   // one connection, one worker
    first.close();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_EQ(sv.coord.registered_workers(), std::size_t{1});
    const auto seen = sv.coord.find_object(Id128::derive("seen"));
    CHECK(seen && seen->dimension(DimensionIndex::KernelReadiness) == DimensionStatus::COLD);
    second.close();
    CHECK(eventually([&] { return sv.coord.registered_workers() == 0; }));
}

WTEST(warm_replica_limit_holds) {
    Coordinator::Config cfg; cfg.warm_replica_limit = 1;
    Service sv(cfg);
    const auto wid = Id128::derive("w");
    auto a = object_in("a", WarmthState::COLD), a2 = object_in("a2", WarmthState::COLD), b = object_in("b", WarmthState::COLD);
    a.set_replica(Id128::derive("r1")); a2.set_replica(Id128::derive("r1")); b.set_replica(Id128::derive("r2"));
    auto c = sv.dial();
    CHECK(hello(c, wid, Id128::derive("b"), {a, a2, b}));
    CHECK(sv.coord.issue_warm(a.id(), WarmthAction::LOAD_MODEL, &wid));
    CHECK(sv.coord.issue_warm(a2.id(), WarmthAction::LOAD_MODEL, &wid));   // the same replica
    CHECK(!sv.coord.issue_warm(b.id(), WarmthAction::LOAD_MODEL, &wid));
}

WTEST(malformed_numbers_and_actions_are_refused) {
    WarmResult res; res.duration_ms = std::numeric_limits<double>::quiet_NaN();
    WireEncoder w; encode_warm_result(w, res);
    const auto nan = w.done();
    WireDecoder r(nan);
    CHECK(!decode_warm_result(r, res));
    WarmTopic t; WarmCmd cmd; cmd.action = static_cast<WarmthAction>(200); t.cmds.push_back(cmd);
    WireEncoder w2; encode_warm_topic(w2, t);
    const auto action = w2.done();
    WireDecoder r2(action);
    WarmTopic back;
    CHECK(!decode_warm_topic(r2, back));
}

// One coordinator per port, and only on the address it was given.
WTEST(the_listener_owns_its_address) {
    net::socket_init();
    net::TcpListener a, b, c;
    CHECK(a.listen("127.0.0.1", 0));
    CHECK(!b.listen("127.0.0.1", a.port()));
    CHECK(!c.listen("127.0.0.256", 0));
}

// A worker that disconnects before reporting leaves no attempt in flight and no
// budget reserved, so wait_until_settled() returns.
WTEST(disconnect_mid_warm_settles_attempts) {
    net::socket_init();
    Coordinator::Config cfg; cfg.host = "127.0.0.1";
    Coordinator coord(cfg);
    CHECK(coord.start());
    std::atomic<bool> stop{false};
    std::thread accept_thread([&] { coord.run_accept_loop(stop); });
    const auto wid = Id128::derive("regression-worker");
    net::TcpConnection worker = net::connect("127.0.0.1", coord.port());
    CHECK(worker.valid());
    CHECK(hello(worker, wid, Id128::derive("regression-boot")));   // registered before the ack is sent
    CHECK(coord.issue_warm(Id128::derive("regression-object"), WarmthAction::LOAD_MODEL, &wid));
    CHECK(coord.in_flight_attempts() == 1);
    worker.close();   // gone without a WARM_RESULT
    while (coord.registered_workers() != 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(coord.in_flight_attempts() == 0);
    CHECK(coord.balanced());
    if (coord.in_flight_attempts() == 0) coord.wait_until_settled();
    stop.store(true);
    coord.stop();
    accept_thread.join();
    net::socket_cleanup();
}

// stop() returns while a peer that never registered is still connected.
WTEST(stop_closes_unregistered_connections) {
    net::socket_init();
    Coordinator::Config cfg; cfg.host = "127.0.0.1";
    Coordinator coord(cfg);
    CHECK(coord.start());
    std::atomic<bool> stop{false};
    std::thread accept_thread([&] { coord.run_accept_loop(stop); });
    net::TcpConnection idle = net::connect("127.0.0.1", coord.port());
    CHECK(idle.valid());
    {   // one round trip: the coordinator is now serving this connection
        Frame f; f.type = MessageType::PING;
        FrameWriter fw(idle); CHECK(fw.write(f));
        FrameReader fr(idle); Frame r;
        CHECK(fr.read(r) && r.type == MessageType::PONG);
    }
    stop.store(true);
    coord.stop();
    accept_thread.join();
    idle.close();
    net::socket_cleanup();
}

// stop() racing the accept loop: a client connects and leaves just as the
// coordinator stops, many times over.
WTEST(stop_races_with_accept) {
    net::socket_init();
    for (int i = 0; i < 100; ++i) {
        Coordinator::Config cfg; cfg.host = "127.0.0.1";
        Coordinator coord(cfg);
        CHECK(coord.start());
        std::atomic<bool> stop{false};
        std::thread accept_thread([&] { coord.run_accept_loop(stop); });
        net::TcpConnection c = net::connect("127.0.0.1", coord.port());
        c.close();
        stop.store(true);
        coord.stop();
        accept_thread.join();
    }
    net::socket_cleanup();
}

// Pass a case name to run only that case.
int main(int argc, char** argv) {
    if (argc > 1) std::erase_if(wtest::registry(), [&](const wtest::Case& c) { return c.name != argv[1]; });
    RUN_TESTS();
}
