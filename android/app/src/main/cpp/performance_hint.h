#pragma once

#include <cstdint>

/** Native Android Performance Hint (ADPF) bridge for the render thread.
 *
 * The NDK entry points in <android/performance_hint.h> are only available on
 * Android 13 (API 33)+; the app supports API 26+, so they are resolved from
 * libandroid.so at runtime instead of adding a hard link-time dependency.
 * When unavailable (older OS or no hint service) every method is a no-op. */
class PerformanceHintSession {
 public:
  PerformanceHintSession() = default;
  ~PerformanceHintSession();
  PerformanceHintSession(const PerformanceHintSession&) = delete;
  PerformanceHintSession& operator=(const PerformanceHintSession&) = delete;

  /** Bind a hint session to the calling render thread. Logs capability/status. */
  void init(int32_t threadId, int64_t initialTargetNs = 16666667);
  /** Update the target work duration (e.g. 16.67 ms at 60 Hz / 33.33 at 30 Hz). */
  void updateTargetNs(int64_t targetNs);
  /** Report the measured work duration of the last render cycle. */
  void reportActualNs(int64_t actualNs);
  /** API 35+: hint the scheduler to prefer power efficiency over performance. */
  void setPowerEfficiency(bool enabled);
  void close();

  bool active() const { return session_ != nullptr; }

 private:
  void* lib_ = nullptr;
  void* manager_ = nullptr;
  void* session_ = nullptr;

  using GetManagerFn = void* (*)();
  using CreateSessionFn = void* (*)(void*, const int32_t*, size_t, int64_t);
  using PreferredRateFn = int64_t (*)(void*);
  using UpdateTargetFn = int (*)(void*, int64_t);
  using ReportActualFn = int (*)(void*, int64_t);
  using CloseSessionFn = void (*)(void*);
  using SetPowerEfficiencyFn = int (*)(void*, bool);

  GetManagerFn getManager_ = nullptr;
  CreateSessionFn createSession_ = nullptr;
  PreferredRateFn preferredRate_ = nullptr;
  UpdateTargetFn updateTarget_ = nullptr;
  ReportActualFn reportActual_ = nullptr;
  CloseSessionFn closeSession_ = nullptr;
  SetPowerEfficiencyFn setPowerEfficiency_ = nullptr;

  int64_t targetNs_ = 0;
  int64_t preferredRateNs_ = 0;
  bool powerEfficiency_ = false;
  bool failed_ = false;
};
