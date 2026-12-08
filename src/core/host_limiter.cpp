#include "host_limiter.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <iomanip>
#include <locale>
#include <random>
#include <sstream>
#include <thread>
#include <vector>

namespace BSD_CORE {

  namespace {
    using clock = std::chrono::steady_clock;

    // Slice size for the wait loops; the same value the RateLimiter uses so a
    // cancel is noticed quickly in both places.
    constexpr auto kWaitSlice = std::chrono::milliseconds(50);

    std::mt19937& rng() {
      static thread_local std::mt19937 gen{std::random_device{}()};
      return gen;
    }

    // uniform in [lo, hi)
    double uniform(double lo, double hi) {
      std::uniform_real_distribution<double> dist(lo, hi);
      return dist(rng());
    }

    std::string to_lower(std::string s) {
      for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return s;
    }

    // Retry-After is either delta-seconds or an HTTP-date (IMF-fixdate).
    // Anything unparsable returns false and the exponential path is used.
    bool parse_retry_after(const std::string& value, std::chrono::seconds& out) {
      if (value.empty()) return false;

      if (std::all_of(value.begin(), value.end(),
                      [](unsigned char c) { return std::isdigit(c) != 0; })) {
        try {
          out = std::chrono::seconds(std::stoll(value));
          return true;
        } catch (...) {
          return false;
        }
      }

      std::tm tm{};
      std::istringstream iss(value);
      iss.imbue(std::locale::classic());
      iss >> std::get_time(&tm, "%a, %d %b %Y %H:%M:%S GMT");
      if (iss.fail()) return false;

#if defined(_WIN32)
      const std::time_t when = _mkgmtime(&tm);
#else
      const std::time_t when = timegm(&tm);
#endif
      if (when == static_cast<std::time_t>(-1)) return false;

      const auto now = std::time(nullptr);
      const auto delta = static_cast<long long>(when) - static_cast<long long>(now);
      out = std::chrono::seconds(std::max<long long>(0, delta));
      return true;
    }

  } // namespace

  std::size_t HostKeyHash::operator()(const HostKey& key) const {
    const std::size_t a = std::hash<std::string>{}(key.scheme);
    const std::size_t b = std::hash<std::string>{}(key.host);
    return a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6) + (a >> 2));
  }

  HostKey host_key_for_url(const std::string& url) {
    HostKey key;
    std::string rest = url;

    const auto scheme_end = rest.find("://");
    if (scheme_end != std::string::npos) {
      key.scheme = to_lower(rest.substr(0, scheme_end));
      rest = rest.substr(scheme_end + 3);
    }

    const auto authority_end = rest.find_first_of("/?#");
    std::string authority = rest.substr(0, authority_end);

    if (const auto at = authority.rfind('@'); at != std::string::npos)
      authority = authority.substr(at + 1);

    if (!authority.empty() && authority.front() == '[') {
      const auto close = authority.find(']');
      if (close != std::string::npos) authority = authority.substr(0, close + 1);
    } else if (const auto colon = authority.rfind(':');
               colon != std::string::npos &&
               authority.find(':') == colon) {
      authority = authority.substr(0, colon);
    }

    key.host = to_lower(authority);
    if (key.host.empty()) key.host = to_lower(url);
    return key;
  }

  HostSlot::~HostSlot() {
    if (!state_) return;
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->inflight > 0) --state_->inflight;
    state_->cv.notify_all();
  }

  HostLimiter::HostLimiter() = default;

  HostLimiter& HostLimiter::instance() {
    static HostLimiter limiter;
    return limiter;
  }

  std::shared_ptr<HostState> HostLimiter::state_for(const HostKey& key) {
    std::lock_guard<std::mutex> lock(map_mutex_);
    if (const auto it = hosts_.find(key); it != hosts_.end()) return it->second;

    // Keep the table bounded: a long-running process may talk to many hosts.
    if (hosts_.size() > 512) {
      const auto now = clock::now();
      for (auto it = hosts_.begin(); it != hosts_.end();) {
        const auto& state = it->second;
        std::lock_guard<std::mutex> state_lock(state->mutex);
        if (state->inflight == 0 && state->cooldown_until <= now)
          it = hosts_.erase(it);
        else
          ++it;
      }
    }

    auto state = std::make_shared<HostState>();
    hosts_[key] = state;
    return state;
  }

  HostLimiter::AcquireResult HostLimiter::acquire(
      const HostKey& key,
      const std::atomic<bool>& cancelled,
      std::chrono::steady_clock::duration cooldown_budget) {
    auto state = state_for(key);
    const auto deadline = clock::now() + cooldown_budget;

    std::unique_lock<std::mutex> lock(state->mutex);
    for (;;) {
      if (cancelled.load(std::memory_order_relaxed)) return {nullptr, true, false};

      const auto now = clock::now();
      if (now < state->cooldown_until) {
        // Refuse to sit in a cooldown that ends beyond the caller's budget
        // (the HEAD probe gets a short one).
        if (state->cooldown_until > deadline) return {nullptr, false, true};
        const auto slice = std::min(
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(kWaitSlice),
          state->cooldown_until - now);
        state->cv.wait_for(lock, slice);
        continue;
      }

      if (state->inflight >= kDefaultHostConcurrency) {
        if (now >= deadline) return {nullptr, false, true};
        state->cv.wait_for(lock, kWaitSlice);
        continue;
      }

      ++state->inflight;
      return {std::shared_ptr<HostSlot>(new HostSlot(state)), false, false};
    }
  }

  void HostLimiter::on_rate_limited(const HostKey& key, const std::string& retry_after) {
    auto state = state_for(key);

    std::chrono::milliseconds delay{0};
    std::chrono::seconds server_delay{0};

    // B2: Retry-After is only ever extended, never shortened, by up to one
    // second of jitter; without it the exponential backoff is jittered in both
    // directions so a batch of chunks does not wake up together.
    if (parse_retry_after(retry_after, server_delay)) {
      delay = std::chrono::duration_cast<std::chrono::milliseconds>(
        server_delay + std::chrono::milliseconds(static_cast<int>(uniform(0.0, 1000.0))));
    } else {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->cooldown_level = std::min(state->cooldown_level + 1, 8);
      auto base = kHostCooldownBase * (1 << (state->cooldown_level - 1));
      if (base > kHostCooldownMax) base = kHostCooldownMax;
      const auto factor = uniform(0.5, 1.5);
      delay = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::duration<double>(base) * factor);
    }

    if (delay > kHostCooldownMax) delay = std::chrono::duration_cast<std::chrono::milliseconds>(kHostCooldownMax);

    std::lock_guard<std::mutex> lock(state->mutex);
    const auto until = clock::now() + delay;
    if (until > state->cooldown_until) state->cooldown_until = until;
    state->cv.notify_all();
  }

  std::shared_ptr<HostSlot> HostLimiter::try_acquire(const HostKey& key) {
    auto state = state_for(key);
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->cooldown_until > clock::now()) return nullptr;
    if (state->inflight >= kDefaultHostConcurrency) return nullptr;
    ++state->inflight;
    return std::shared_ptr<HostSlot>(new HostSlot(state));
  }

  std::chrono::steady_clock::time_point HostLimiter::next_available(const HostKey& key) const {
    // state_for() is not const; this query only needs the row if it exists.
    std::shared_ptr<HostState> state;
    {
      std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(map_mutex_));
      const auto it = hosts_.find(key);
      if (it == hosts_.end()) return clock::now();
      state = it->second;
    }

    const auto now = clock::now();
    std::lock_guard<std::mutex> lock(state->mutex);

    // A cooldown has a real deadline.
    if (state->cooldown_until > now) return state->cooldown_until;

    // At the ceiling there is no deadline: a slot frees whenever a request
    // finishes. Report one scheduler tick ahead so a caller that treats the
    // value as a wake-up time waits instead of busy-looping, instead of
    // returning "now" (which would spin).
    if (state->inflight >= kDefaultHostConcurrency) return now + kHostSchedulerTick;

    return now;
  }

  void HostLimiter::set_limit(const void* owner, std::uint64_t bytes_per_second) {
    {
      std::lock_guard<std::mutex> lock(budget_mutex_);
      limits_[owner] = bytes_per_second;
    }
    recompute_budget();
  }

  void HostLimiter::clear_limit(const void* owner) {
    {
      std::lock_guard<std::mutex> lock(budget_mutex_);
      limits_.erase(owner);
    }
    recompute_budget();
  }

  void HostLimiter::recompute_budget() {
    std::uint64_t min_rate = 0;
    {
      std::lock_guard<std::mutex> lock(budget_mutex_);
      for (const auto& [owner, rate] : limits_) {
        if (rate == 0) continue;
        if (min_rate == 0 || rate < min_rate) min_rate = rate;
      }
    }
    budget_.set_rate(min_rate);
  }

} // namespace BSD_CORE
