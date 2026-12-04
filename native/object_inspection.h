#pragma once

#include "napi_values.h"
#include <algorithm>
#include <vector>

namespace arkts {
template <typename Visit>
bool WalkPropertyDescriptors(napi_env env, napi_value owner, bool ownOnly, Visit visit,
                             uint32_t maxDepth = 16) {
  napi_value global;
  Check(napi_get_global(env, &global));
  napi_value objectCtor = Get(env, global, "Object"), functionCtor = Get(env, global, "Function");
  napi_value objectProto = Get(env, objectCtor, "prototype"),
             functionProto = Get(env, functionCtor, "prototype");
  napi_value getDescriptor = Get(env, objectCtor, "getOwnPropertyDescriptor");
  const uint32_t limitDepth = std::min<uint32_t>(std::max<uint32_t>(maxDepth, 1), 32);
  for (uint32_t depth = 0; depth < limitDepth; depth++) {
    const auto type = TypeOf(env, owner);
    if (type != napi_object && type != napi_function)
      return false;
    bool stop;
    Check(napi_strict_equals(env, owner, objectProto, &stop));
    if (stop)
      return false;
    Check(napi_strict_equals(env, owner, functionProto, &stop));
    if (stop)
      return false;
    napi_value names;
    Check(napi_get_all_property_names(env, owner, napi_key_own_only, napi_key_skip_symbols,
                                      napi_key_numbers_to_strings, &names));
    const uint32_t count = ArraySize(env, names);
    if (count > 4096)
      throw Error{"SIZE_LIMIT", "Too many properties on one object"};
    for (uint32_t i = 0; i < count; i++) {
      napi_value key = Element(env, names, i);
      auto describe = [&] {
        // Reading a property descriptor leaves ordinary accessors unevaluated.
        napi_value args[] = {owner, key}, descriptor;
        Check(napi_call_function(env, objectCtor, getDescriptor, 2, args, &descriptor));
        return descriptor;
      };
      if (!visit(Text(env, key), depth, describe))
        return true;
    }
    if (ownOnly)
      return false;
    napi_value next;
    Check(napi_get_prototype(env, owner, &next));
    owner = next;
  }
  return true;
}

std::string SafeClassName(napi_env env, napi_value value, napi_valuetype type);
napi_value DescriptorValue(napi_env env, napi_value descriptor);
napi_value InspectLiveObject(napi_env env, napi_value receiver, napi_value input);
napi_value DumpValue(napi_env env, napi_value value, uint32_t maxDepth, uint32_t maxKeys, uint32_t maxItems,
                     size_t maxStringBytes, size_t &textBudget, std::vector<napi_value> &visiting,
                     uint32_t depth);

} // namespace arkts
