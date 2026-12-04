#include "bridge_state.h"
#include "napi_values.h"
#include <cstring>
#include <sys/syscall.h>
#include <unistd.h>

namespace arkts {
State state;

uint32_t Tid() { return static_cast<uint32_t>(syscall(SYS_gettid)); }

#define BRIDGE_EXPORT extern "C" __attribute__((visibility("default")))

BRIDGE_EXPORT uint32_t frida_arkts_bridge_ready() {
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.ready ? 1u : 0u;
}

BRIDGE_EXPORT uint32_t frida_arkts_bridge_pending_callbacks(uint32_t session) {
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.ready || state.sessions.count(session) == 0)
    return 0;
  const auto it = state.pendingCallbackCounts.find(session);
  return it == state.pendingCallbackCounts.end() ? 0u : it->second;
}

BRIDGE_EXPORT uint32_t frida_arkts_bridge_open() {
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.ready || state.sessions.size() >= kMaxSessions || state.next_session == 0)
    return 0;
  const uint32_t id = state.next_session++;
  state.sessions.insert(id);
  return id;
}

BRIDGE_EXPORT uint32_t frida_arkts_bridge_submit(uint32_t session, const char *input) {
  if (input == nullptr)
    return 0;
  const size_t length = strnlen(input, kMaxBytes + 1);
  if (length > kMaxBytes)
    return 0;
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.ready || state.sessions.count(session) == 0 || state.requests.size() >= kMaxRequests ||
      state.next_request == 0)
    return 0;
  auto request = std::make_shared<Request>();
  request->id = state.next_request++;
  request->session = session;
  request->origin = Tid();
  request->input.assign(input, length);
  auto data = std::make_unique<std::shared_ptr<Request>>(request);
  const napi_status status = napi_call_threadsafe_function(state.queue, data.get(), napi_tsfn_nonblocking);
  if (status != napi_ok)
    return 0;
  data.release();
  state.requests.emplace(request->id, request);
  return request->id;
}

BRIDGE_EXPORT int32_t frida_arkts_bridge_read(uint32_t session, uint32_t ticket, char *output,
                                              uint32_t capacity) {
  std::lock_guard<std::mutex> lock(state.mutex);
  const auto found = state.requests.find(ticket);
  if (state.sessions.count(session) == 0 || found == state.requests.end() ||
      found->second->session != session)
    return -1;
  const auto &request = found->second;
  if (!request->ready)
    return 0;
  const uint32_t size = request->output.size() + 1;
  if (output != nullptr && capacity >= size) {
    std::memcpy(output, request->output.c_str(), size);
    if (request->delivered)
      *request->delivered = true;
  }
  return static_cast<int32_t>(size);
}

// Called with the transport lock held. Dispatch reaps VM-owned references
// on the owner thread, including after release of an unread response.
static void QueueResourceReap() {
  if (state.ready && state.queue != nullptr) {
    auto data = std::make_unique<std::shared_ptr<Request>>(std::make_shared<Request>());
    if (napi_call_threadsafe_function(state.queue, data.get(), napi_tsfn_nonblocking) == napi_ok)
      data.release();
  }
}

BRIDGE_EXPORT uint32_t frida_arkts_bridge_release(uint32_t session, uint32_t ticket) {
  std::lock_guard<std::mutex> lock(state.mutex);
  auto found = state.requests.find(ticket);
  if (found == state.requests.end() || found->second->session != session)
    return 0;
  const auto &request = found->second;
  const bool abandoned = request->ready && request->delivered && !*request->delivered;
  state.requests.erase(found);
  if (abandoned)
    QueueResourceReap();
  return 1;
}

BRIDGE_EXPORT uint32_t frida_arkts_bridge_release_object(uint32_t session, uint32_t objectId) {
  std::lock_guard<std::mutex> lock(state.mutex);
  if (!state.ready || state.sessions.count(session) == 0 || objectId == 0)
    return 0;
  if (state.pendingObjectReaps.size() >= kMaxLiveObjects * 2)
    return 0;
  state.pendingObjectReaps.emplace_back(session, objectId);
  QueueResourceReap();
  return 1;
}

BRIDGE_EXPORT uint32_t frida_arkts_bridge_close(uint32_t session) {
  std::lock_guard<std::mutex> lock(state.mutex);
  const uint32_t removed = state.sessions.erase(session);
  state.pendingCallbackCounts.erase(session);
  for (auto i = state.requests.begin(); i != state.requests.end();) {
    if (i->second->session == session)
      i = state.requests.erase(i);
    else
      ++i;
  }
  QueueResourceReap();
  return removed;
}
} // namespace arkts
