#include "performance_hint.h"

#include <android/api-level.h>
#include <android/log.h>
#include <dlfcn.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "InfinityEdge", __VA_ARGS__)

PerformanceHintSession::~PerformanceHintSession() { close(); }

void PerformanceHintSession::init(int32_t threadId, int64_t initialTargetNs) {
  if (session_) return;
  const int api = android_get_device_api_level();
  if (api < 33) {
    LOGI("ADPF hints unavailable (API %d < 33)", api);
    return;
  }
  if (!lib_) lib_ = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
  if (!lib_) {
    const char* why = dlerror();
    LOGI("ADPF hints unavailable: libandroid.so load failed (%s)", why ? why : "?");
    return;
  }
  getManager_ = reinterpret_cast<GetManagerFn>(dlsym(lib_, "APerformanceHint_getManager"));
  createSession_ = reinterpret_cast<CreateSessionFn>(dlsym(lib_, "APerformanceHint_createSession"));
  preferredRate_ =
      reinterpret_cast<PreferredRateFn>(dlsym(lib_, "APerformanceHint_getPreferredUpdateRateNanos"));
  updateTarget_ = reinterpret_cast<UpdateTargetFn>(dlsym(lib_, "APerformanceHint_updateTargetWorkDuration"));
  reportActual_ = reinterpret_cast<ReportActualFn>(dlsym(lib_, "APerformanceHint_reportActualWorkDuration"));
  closeSession_ = reinterpret_cast<CloseSessionFn>(dlsym(lib_, "APerformanceHint_closeSession"));
  setPowerEfficiency_ =
      reinterpret_cast<SetPowerEfficiencyFn>(dlsym(lib_, "APerformanceHint_setPreferPowerEfficiency"));
  if (!getManager_ || !createSession_ || !updateTarget_ || !reportActual_ || !closeSession_) {
    LOGI("ADPF hints unavailable: symbols missing on API %d", api);
    return;
  }
  manager_ = getManager_();
  if (!manager_) {
    LOGI("ADPF hints unavailable: no PerformanceHintManager on API %d", api);
    return;
  }
  int64_t targetNs = initialTargetNs > 0 ? initialTargetNs : 16666667;
  if (preferredRate_) preferredRateNs_ = preferredRate_(manager_);
  int32_t tid = threadId;
  session_ = createSession_(manager_, &tid, 1, targetNs);
  if (!session_) {
    LOGI("ADPF hints unavailable: createSession failed (API %d, thread %d)", api, threadId);
    return;
  }
  targetNs_ = targetNs;
  LOGI("ADPF hints enabled: API %d thread=%d target=%.2fms preferred=%.2fms%s", api, threadId,
       static_cast<double>(targetNs_) / 1.0e6,
       preferredRateNs_ > 0 ? static_cast<double>(preferredRateNs_) / 1.0e6 : -1.0,
       setPowerEfficiency_ ? " (power-efficiency control available)" : "");
}

void PerformanceHintSession::updateTargetNs(int64_t targetNs) {
  if (!session_ || failed_ || targetNs <= 0 || targetNs == targetNs_) return;
  targetNs_ = targetNs;
  const int r = updateTarget_(session_, targetNs_);
  if (r != 0) {
    LOGI("ADPF updateTargetWorkDuration failed (%d); disabling hints", r);
    failed_ = true;
  }
}

void PerformanceHintSession::reportActualNs(int64_t actualNs) {
  if (!session_ || failed_ || actualNs <= 0) return;
  const int r = reportActual_(session_, actualNs);
  if (r != 0) {
    LOGI("ADPF reportActualWorkDuration failed (%d); disabling hints", r);
    failed_ = true;
  }
}

void PerformanceHintSession::setPowerEfficiency(bool enabled) {
  if (!session_ || failed_ || !setPowerEfficiency_ || enabled == powerEfficiency_) return;
  if (setPowerEfficiency_(session_, enabled) == 0) {
    powerEfficiency_ = enabled;
    LOGI("ADPF prefer power efficiency: %s", enabled ? "on" : "off");
  }
}

void PerformanceHintSession::close() {
  if (session_ && closeSession_) {
    closeSession_(session_);
    session_ = nullptr;
  }
  manager_ = nullptr;
  if (lib_) {
    dlclose(lib_);
    lib_ = nullptr;
  }
  getManager_ = nullptr;
  createSession_ = nullptr;
  preferredRate_ = nullptr;
  updateTarget_ = nullptr;
  reportActual_ = nullptr;
  closeSession_ = nullptr;
  setPowerEfficiency_ = nullptr;
  targetNs_ = 0;
  powerEfficiency_ = false;
  failed_ = false;
}
