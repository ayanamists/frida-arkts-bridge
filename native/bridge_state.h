#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <napi/native_api.h>
#include <set>
#include <string>
#include <vector>

namespace arkts {
constexpr size_t kMaxRequests = 256;
constexpr size_t kMaxSessions = 64;
constexpr size_t kMaxMethods = 1024;
constexpr size_t kMaxHeapTypes = 4096;
constexpr uint32_t kMaxLiveObjects = 16384;
constexpr size_t kMaxCallbacks = 512;

struct Method {
  std::string id, root, name, kind, result;
  std::vector<std::string> parameters;
};

struct Root {
  napi_ref receiver;
  std::string kind;
};

struct DiscoveredMethod {
  uint32_t session, ticket;
  std::shared_ptr<bool> delivered;
  napi_ref receiver, function;
};

struct HeapType {
  std::string name, module, file;
  napi_ref prototype, constructor;
};

struct LiveObject {
  uint32_t session, ticket;
  std::shared_ptr<bool> delivered;
  napi_ref receiver;
};

struct Request {
  uint32_t session, id, origin;
  std::string input, output;
  bool ready = false;
  std::shared_ptr<bool> delivered;
  uint32_t callbackDelivery = 0;
  bool callbackRegistration = false;
};

struct CallbackToken {
  uint32_t session, id;
};

struct CallbackRegistration {
  napi_ref function;
  uint32_t ticket;
  std::shared_ptr<bool> delivered;
};

struct CallbackCall {
  CallbackToken callback;
  napi_deferred deferred;
  napi_ref arguments;
  uint32_t ticket = 0;
  std::shared_ptr<bool> delivered;
};

struct Snapshot {
  uint32_t session;
  int fd;
  uint32_t size;
};

struct State {
  // Only transport state is shared. NAPI references and method metadata are
  // accessed exclusively by the registering ArkTS environment's thread.
  std::mutex mutex;
  napi_env env = nullptr;
  napi_threadsafe_function queue = nullptr;
  uint32_t owner = 0, next_session = 1, next_request = 1;
  bool ready = false;
  std::set<uint32_t> sessions;
  std::map<uint32_t, std::shared_ptr<Request>> requests;
  std::map<std::string, Root> roots;
  std::map<std::string, Method> methods;
  napi_ref snapshotter = nullptr;
  uint32_t next_snapshot = 1;
  std::map<uint32_t, Snapshot> snapshots;
  uint32_t next_discovery = 1;
  std::map<std::string, DiscoveredMethod> discovered;
  std::vector<HeapType> heapTypes;
  uint32_t nextLiveObject = 1;
  std::map<uint32_t, LiveObject> liveObjects;
  std::map<std::pair<uint32_t, uint32_t>, CallbackRegistration> callbacks;
  uint32_t nextCallbackCall = 1;
  std::map<uint32_t, CallbackCall> callbackCalls;
  // Protected by state.mutex so Gadget can check/queue without touching NAPI.
  std::map<uint32_t, uint32_t> pendingCallbackCounts;
  std::vector<std::pair<uint32_t, uint32_t>> pendingObjectReaps;
};

extern State state;
uint32_t Tid();
void Dispatch(napi_env env, napi_value callback, void *context, void *data);
} // namespace arkts
