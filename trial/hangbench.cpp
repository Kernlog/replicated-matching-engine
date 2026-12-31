// hangbench <base port> <rate> <hang s, 0 = for good> <ms per sync, 0 = hang> <down: 0|1> <hang dir> <pid1> <pid2> <pid3>
#include <signal.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <asio.hpp>
#include "codec/client_record.hpp"
#include "gateway/client.hpp"
#include "gateway/protocol.hpp"
using namespace rme; using namespace std::chrono_literals; using Clock = std::chrono::steady_clock;
double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
long rss(int pid) { std::ifstream in("/proc/" + std::to_string(pid) + "/status"); std::string l; while (std::getline(in, l)) if (l.rfind("VmRSS:", 0) == 0) return std::atol(l.c_str() + 6); return 0; }
std::vector<std::uint16_t> ports; std::atomic<int> lead{0}; std::atomic<std::uint64_t> flood_acks{0}; std::atomic<bool> stop{false};
struct Probe { std::atomic<std::int64_t> since{0}; std::atomic<double> worst{0}, usual{0}; std::atomic<int> warm{0}, acks{0}, gave_up{0}; };
void flood(int rate) {
  std::uint64_t nonce = 1'000'000; int at = lead;
  while (!stop) { try {
    asio::io_context io; asio::ip::tcp::socket s(io); s.connect({asio::ip::make_address("127.0.0.1"), ports[static_cast<std::size_t>(at)]}); s.set_option(asio::ip::tcp::no_delay(true)); s.non_blocking(true);
    std::vector<std::byte> out; gateway::encode_submit(codec::encode_register(++nonce), out); io::FrameDecoder d(1 << 20); asio::error_code e; std::uint64_t session = 0, seq = 1; std::size_t sent = 0; auto last = Clock::now(), next = last; int go = -1; std::uint64_t open = 1;
    while (!stop && go < 0) {
      auto sp = d.writable(); const std::size_t n = s.read_some(asio::buffer(sp.data(), sp.size()), e); if (e && e != asio::error::would_block) break; d.commit(e ? 0 : n);
      while (auto f = d.next()) { if (f->type == static_cast<std::uint16_t>(gateway::FrameType::kAck)) { last = Clock::now(); --open; if (session == 0) { if (auto a = gateway::decode_ack(f->body)) session = a->client; next = last; } else ++flood_acks; } else if (auto r = gateway::decode_redirect(f->body)) go = r->leader ? static_cast<int>(r->leader) - 1 : (at + 1) % 3; }
      const auto now = Clock::now(); if (open > 0 && now - last > 400ms) go = (at + 1) % 3;
      if (session != 0) { if (next < now - 20ms) next = now - 20ms; while (next <= now && out.size() < (1 << 18)) { gateway::encode_submit(codec::encode(engine::ClientCommand{.client = session, .seq = seq++, .command = engine::Cancel{OrderId(1)}}), out); ++open; next += std::chrono::nanoseconds(1'000'000'000LL / rate); } if (open == 0) last = now; }
      if (sent < out.size()) { sent += s.write_some(asio::buffer(out.data() + sent, out.size() - sent), e); if (e && e != asio::error::would_block) break; if (sent == out.size()) { out.clear(); sent = 0; } } else std::this_thread::sleep_for(50us);
    }
    at = go >= 0 ? go : (at + 1) % 3; } catch (const std::exception&) { at = (at + 1) % 3; } std::this_thread::sleep_for(5ms); }
}
int main(int, char** a) {
  const int base = std::atoi(a[1]), rate = std::atoi(a[2]), hang = std::atoi(a[3]), slow = std::atoi(a[4]), down = std::atoi(a[5]); const std::string dir = a[6]; const std::array<int, 3> pid{std::atoi(a[7]), std::atoi(a[8]), std::atoi(a[9])};
  for (int i = 1; i <= 3; ++i) ports.push_back(static_cast<std::uint16_t>(base + 10 + i));
  constexpr int kProbes = 4; std::array<Probe, kProbes> probes; std::atomic<std::int64_t> began{0}, old_last{0}, new_first{0}; std::atomic<int> was{-1}; std::atomic<std::uint64_t> old_acks{0}, new_acks{0};
  const auto t0 = Clock::now(); const auto since = [&] { return static_cast<std::int64_t>(ms(Clock::now() - t0) * 1000) + 1; }; std::vector<std::thread> threads; const auto every = std::chrono::microseconds(1'000'000 * kProbes / std::min(rate, 400));
  for (int k = 0; k < kProbes; ++k) threads.emplace_back([&, k] { Probe& p = probes[static_cast<std::size_t>(k)]; gateway::ClientOptions o; for (auto port : ports) o.members.push_back({"127.0.0.1", port}); o.nonce = 100 + static_cast<std::uint64_t>(k); o.give_up_after = 300s; gateway::Client c(o);
    try { c.open(); auto next = Clock::now(); while (!stop) { const auto t = Clock::now(); p.since = since(); c.submit(engine::Cancel{OrderId(1)}); const double took = ms(Clock::now() - t); const std::int64_t b = began, now = since(); const std::int64_t started = p.since; p.since = 0; ++p.warm;
        if (b == 0) { p.usual = std::max<double>(p.usual, took); lead = static_cast<int>(c.target()); } else { if (now > b) { p.worst = std::max<double>(p.worst, took); ++p.acks; } if (started > b) { if (static_cast<int>(c.target()) == was) { old_last = now - b; ++old_acks; } else { std::int64_t none = 0; new_first.compare_exchange_strong(none, now - b); ++new_acks; } } }
        next = std::max(next + every, Clock::now() - 20ms); std::this_thread::sleep_until(next); } } catch (const std::exception&) { ++p.gave_up; } });
  while (std::ranges::any_of(probes, [](const Probe& p) { return p.warm < 5; })) std::this_thread::sleep_for(5ms);
  if (rate > 400) threads.emplace_back(flood, rate - 400);
  std::this_thread::sleep_for(1500ms); const int l = lead; if (down) { ::kill(pid[static_cast<std::size_t>((l + 1) % 3)], SIGKILL); std::this_thread::sleep_for(1s); }
  const std::uint64_t f0 = flood_acks; std::this_thread::sleep_for(1s); const double usual_rate = static_cast<double>(flood_acks - f0);
  const auto lp = static_cast<std::size_t>(l); const long before = rss(pid[lp]); long most = 0, others = 0, at20 = 0; was = l; const std::string file = dir + "/" + std::to_string(l + 1);
  began = since(); std::ofstream(file) << slow << std::flush; const auto h = Clock::now(); const std::uint64_t f1 = flood_acks; const double seconds = hang ? hang : 45; std::uint64_t during = 0;
  while (Clock::now() - h < std::chrono::duration<double>(seconds)) { most = std::max(most, rss(pid[lp])); for (std::size_t i = 0; i < 3; ++i) if (i != lp) others = std::max(others, rss(pid[i])); if (at20 == 0 && Clock::now() - h > 20s) at20 = rss(pid[lp]); std::this_thread::sleep_for(50ms); }
  during = flood_acks - f1; const long end = rss(pid[lp]); double stuck = 0;
  if (hang) { std::remove(file.c_str()); std::this_thread::sleep_for(4s); }
  const std::int64_t now = since(); double worst = 0, usual = 0; int gave = 0; for (Probe& p : probes) { worst = std::max<double>(worst, p.worst); usual = std::max<double>(usual, p.usual); gave += p.gave_up; if (const std::int64_t s = p.since; s != 0) stuck = std::max(stuck, static_cast<double>(now - s) / 1000); }
  std::printf("rate=%d hang=%d slow=%d down=%d longest_wait_ms=%.0f still_waiting_ms=%.0f usual_max_ms=%.1f old_leader_acks=%lu until_ms=%.0f new_leader_acks=%lu from_ms=%.0f flood_per_s=%.0f/%.0f gave_up=%d hung_rss_mb before=%.1f max=%.1f at20s=%.1f end=%.1f others_max=%.1f\n", rate, hang, slow, down, worst, stuck, usual, old_acks.load(), static_cast<double>(old_last) / 1000, new_acks.load(), static_cast<double>(new_first) / 1000, static_cast<double>(during) / seconds, usual_rate, gave, before / 1024.0, most / 1024.0, at20 / 1024.0, end / 1024.0, others / 1024.0);
  std::fflush(stdout); std::_Exit(0);
}
