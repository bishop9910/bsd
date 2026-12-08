#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "rate_limiter.hpp"

namespace BSD_CORE {

  /* B1 / A4: how many requests may be in flight against one origin at a
   * time. Fixed here on purpose; a bsd_options field can be appended later
   * without breaking the ABI. */
  constexpr int kDefaultHostConcurrency = 4;

  /* B4b: prepare() only gets this long to get past a cooldown before it
   * gives up and reports a retryable error to the caller. */
  constexpr auto kHostHeadCooldownBudget = std::chrono::seconds(3);

  /* B2: exponential backoff used when the server sends no Retry-After. */
  constexpr auto kHostCooldownBase = std::chrono::seconds(2);
  constexpr auto kHostCooldownMax  = std::chrono::seconds(60);

  /* Scheduler wake-up granularity: a host that is only at its concurrency
   * ceiling has no deadline, so queries report "about one tick from now"
   * instead of "now" to keep callers from spinning. */
  constexpr auto kHostSchedulerTick = std::chrono::milliseconds(50);

  /* Only the process is coordinated: two bsd_core instances (or two
   * processes) do not share this table. The port is deliberately ignored,
   * so http://host:8080 and https://host share one entry (B3). */
  struct HostKey {
    std::string scheme;
    std::string host;

    bool operator==(const HostKey& other) const = default;
  };

  struct HostKeyHash {
    std::size_t operator()(const HostKey& key) const;
  };

  HostKey host_key_for_url(const std::string& url);

  class HostLimiter;

  /* One row of the process-wide table. */
  struct HostState {
    std::mutex mutex;
    std::condition_variable_any cv;
    int inflight = 0;
    int cooldown_level = 0;
    std::chrono::steady_clock::time_point cooldown_until{};
  };

  /* Holds one in-flight slot of a host; released when it goes away. */
  class HostSlot {
  public:
    HostSlot(HostSlot&&) = delete;
    HostSlot& operator=(HostSlot&&) = delete;
    HostSlot(const HostSlot&) = delete;
    HostSlot& operator=(const HostSlot&) = delete;
    ~HostSlot();

  private:
    friend class HostLimiter;

    explicit HostSlot(std::shared_ptr<HostState> state) : state_(std::move(state)) {}

    std::shared_ptr<HostState> state_;
  };

  /*
   * Process-wide per-host admission control plus the process-wide byte
   * pacer. Rows are only added by downloads that are actually running, so
   * the table stays small in practice.
   */
  class HostLimiter {
  public:
    static HostLimiter& instance();

    struct AcquireResult {
      std::shared_ptr<HostSlot> slot;
      bool cancelled = false;
      bool timed_out = false;
    };

    /* Waits for the host cooldown and for a free in-flight slot. The wait is
     * sliced so a cancel is picked up quickly; when cooldown_budget is
     * finite and expires first, timed_out is set. */
    AcquireResult acquire(const HostKey& key,
                          const std::atomic<bool>& cancelled,
                          std::chrono::steady_clock::duration cooldown_budget);

    /* Non-blocking admission used by the P2 scheduler: succeeds only when the
     * host is not cooling down and has a free slot right now. */
    std::shared_ptr<HostSlot> try_acquire(const HostKey& key);

    /* Earliest moment a request to this host could be admitted: the cooldown
     * deadline, or now when the host is merely at its slot ceiling. */
    std::chrono::steady_clock::time_point next_available(const HostKey& key) const;

    /* Called for every 429 / 503 answer: pushes the host cooldown out. */
    void on_rate_limited(const HostKey& key, const std::string& retry_after);

    /* A2: the process budget is the smallest non-zero limit of the downloads
     * that are running right now; zero means "not limited" and is ignored. */
    void set_limit(const void* owner, std::uint64_t bytes_per_second);
    void clear_limit(const void* owner);

    RateLimiter& limiter() { return budget_; }

  private:
    HostLimiter();

    std::shared_ptr<HostState> state_for(const HostKey& key);
    void recompute_budget();

    std::mutex map_mutex_;
    // Strong references on purpose: the cooldown state must outlive the slots
    // of a burst, otherwise a new HostState would lose the cooldown between
    // two rounds of retries. Idle rows are pruned when the table grows.
    std::unordered_map<HostKey, std::shared_ptr<HostState>, HostKeyHash> hosts_;

    std::mutex budget_mutex_;
    std::unordered_map<const void*, std::uint64_t> limits_;
    RateLimiter budget_{0};
  };

} // namespace BSD_CORE
