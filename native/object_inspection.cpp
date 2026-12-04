#include "object_inspection.h"
#include "byte_views.h"
#include <algorithm>
#include <cmath>

namespace arkts {
static napi_value SafeOwnDataProperty(napi_env env, napi_value target, const char *propName) {
  napi_value global, objectCtor, getDesc, key, desc;
  if (napi_get_global(env, &global) != napi_ok) {
    ClearException(env);
    return nullptr;
  }
  if (napi_get_named_property(env, global, "Object", &objectCtor) != napi_ok) {
    ClearException(env);
    return nullptr;
  }
  if (napi_get_named_property(env, objectCtor, "getOwnPropertyDescriptor", &getDesc) != napi_ok) {
    ClearException(env);
    return nullptr;
  }
  if (napi_create_string_utf8(env, propName, NAPI_AUTO_LENGTH, &key) != napi_ok) {
    ClearException(env);
    return nullptr;
  }
  napi_value args[] = {target, key};
  if (napi_call_function(env, objectCtor, getDesc, 2, args, &desc) != napi_ok) {
    ClearException(env);
    return nullptr;
  }
  napi_valuetype descType;
  if (napi_typeof(env, desc, &descType) != napi_ok || descType != napi_object) {
    ClearException(env);
    return nullptr;
  }
  napi_value valueKey;
  if (napi_create_string_utf8(env, "value", NAPI_AUTO_LENGTH, &valueKey) != napi_ok) {
    ClearException(env);
    return nullptr;
  }
  bool hasValue = false;
  if (napi_has_own_property(env, desc, valueKey, &hasValue) != napi_ok || !hasValue) {
    ClearException(env);
    return nullptr;
  }
  napi_value val;
  if (napi_get_named_property(env, desc, "value", &val) != napi_ok) {
    ClearException(env);
    return nullptr;
  }
  return val;
}

std::string SafeClassName(napi_env env, napi_value value, napi_valuetype type) {
  if (type == napi_function) {
    napi_value nameVal = SafeOwnDataProperty(env, value, "name");
    if (nameVal != nullptr) {
      const auto name = SafeBoundedString(env, nameVal, 256);
      if (!name.empty())
        return name;
    }
    return "Function";
  }
  if (type == napi_object) {
    uint8_t *raw = nullptr;
    size_t byteLen = 0;
    std::string viewName;
    if (SafeBytesInfo(env, value, raw, byteLen, viewName))
      return viewName;
    bool isArr = false;
    if (napi_is_array(env, value, &isArr) == napi_ok && isArr)
      return "Array";
    bool isPromise = false;
    if (napi_is_promise(env, value, &isPromise) == napi_ok && isPromise)
      return "Promise";
    bool isDate = false;
    if (napi_is_date(env, value, &isDate) == napi_ok && isDate)
      return "Date";
    napi_value proto;
    if (napi_get_prototype(env, value, &proto) == napi_ok) {
      napi_valuetype protoType;
      if (napi_typeof(env, proto, &protoType) == napi_ok && protoType == napi_object) {
        napi_value ctor = SafeOwnDataProperty(env, proto, "constructor");
        if (ctor != nullptr) {
          napi_valuetype ctorType;
          if (napi_typeof(env, ctor, &ctorType) == napi_ok && ctorType == napi_function) {
            napi_value nameVal = SafeOwnDataProperty(env, ctor, "name");
            if (nameVal != nullptr) {
              const auto name = SafeBoundedString(env, nameVal, 256);
              if (!name.empty())
                return name;
            }
          }
        }
      }
    }
    ClearException(env);
  }
  return "Object";
}

napi_value DescriptorValue(napi_env env, napi_value descriptor) {
  bool dataProperty;
  Check(napi_has_own_property(env, descriptor, String(env, "value"), &dataProperty));
  return dataProperty ? Get(env, descriptor, "value") : nullptr;
}

const char *PropertyValueType(napi_env env, napi_value value, napi_valuetype type) {
  switch (type) {
  case napi_undefined:
    return "undefined";
  case napi_null:
    return "null";
  case napi_boolean:
    return "boolean";
  case napi_number:
    return "number";
  case napi_string:
    return "string";
  case napi_symbol:
    return "symbol";
  case napi_bigint:
    return "bigint";
  case napi_object: {
    uint8_t *raw = nullptr;
    size_t byteLen = 0;
    std::string viewName;
    if (SafeBytesInfo(env, value, raw, byteLen, viewName))
      return "bytes";
    bool array = false;
    Check(napi_is_array(env, value, &array));
    if (array)
      return "array";
    bool promise = false;
    Check(napi_is_promise(env, value, &promise));
    if (promise)
      return "promise";
    bool date = false;
    Check(napi_is_date(env, value, &date));
    return date ? "date" : "object";
  }
  default:
    return "other";
  }
}

napi_value InspectLiveObject(napi_env env, napi_value receiver, napi_value input) {
  const bool ownOnly = OptionalBool(env, input, "ownOnly", false);
  const uint32_t offset = OptionalUint32(env, input, "offset", 0, 16384);
  const uint32_t maxMembers = OptionalUint32(env, input, "limit", 256, 2048);
  const size_t maxStringBytes = OptionalUint32(env, input, "maxStringBytes", 256, 65536);
  const uint32_t maxDepth = OptionalUint32(env, input, "maxDepth", 16, 32);
  size_t textBudget = 262144;
  napi_value members;
  Check(napi_create_array(env, &members));
  uint32_t seen = 0, index = 0;
  const bool truncated = WalkPropertyDescriptors(
      env, receiver, ownOnly,
      [&](const std::string &name, uint32_t depth, const auto &describe) {
        if (depth != 0 && name == "constructor")
          return true;
        if (seen++ < offset)
          return true;
        if (index == maxMembers || name.size() > textBudget)
          return false;
        const napi_value descriptor = describe();
        if (TypeOf(env, descriptor) == napi_undefined)
          return true;
        textBudget -= name.size();
        napi_value member = Object(env);
        SetText(env, member, "name", name);
        SetNumber(env, member, "declaringDepth", depth);
        const napi_value value = DescriptorValue(env, descriptor);
        if (value == nullptr) {
          SetText(env, member, "kind", "accessor");
          SetBool(env, member, "getter", TypeOf(env, Get(env, descriptor, "get")) == napi_function);
          SetBool(env, member, "setter", TypeOf(env, Get(env, descriptor, "set")) == napi_function);
        } else {
          const auto type = TypeOf(env, value);
          if (type == napi_function) {
            SetText(env, member, "kind", "method");
          } else {
            SetText(env, member, "kind", "data");
            SetText(env, member, "valueType", PropertyValueType(env, value, type));
            if (type == napi_string) {
              size_t bytes;
              Check(napi_get_value_string_utf8(env, value, nullptr, 0, &bytes));
              if (bytes <= maxStringBytes && bytes <= textBudget) {
                Set(env, member, "value", value);
                textBudget -= bytes;
              } else {
                SetBool(env, member, "valueOmitted", true);
              }
            } else if (type == napi_bigint) {
              napi_value text;
              if (napi_coerce_to_string(env, value, &text) == napi_ok) {
                const auto str = SafeBoundedString(env, text, maxStringBytes);
                if (!str.empty() && str.size() <= textBudget) {
                  SetText(env, member, "value", str + "n");
                  textBudget -= str.size();
                }
              } else {
                ClearException(env);
              }
            } else if (type == napi_null || type == napi_boolean ||
                       (type == napi_number && Matches(env, value, "number"))) {
              Set(env, member, "value", value);
            }
          }
        }
        Check(napi_set_element(env, members, index++, member));
        return true;
      },
      maxDepth);
  napi_value result = Object(env);
  SetText(env, result, "className", SafeClassName(env, receiver, TypeOf(env, receiver)));
  Set(env, result, "members", members);
  SetBool(env, result, "truncated", truncated);
  return result;
}

napi_value DumpValue(napi_env env, napi_value value, uint32_t maxDepth, uint32_t maxKeys, uint32_t maxItems,
                     size_t maxStringBytes, size_t &textBudget, std::vector<napi_value> &visiting,
                     uint32_t depth) {
  const auto type = TypeOf(env, value);
  if (type == napi_null || type == napi_boolean)
    return value;
  if (type == napi_undefined)
    return String(env, "[undefined]");
  if (type == napi_number) {
    double d = 0;
    Check(napi_get_value_double(env, value, &d));
    if (std::isnan(d))
      return String(env, "[NaN]");
    if (std::isinf(d))
      return String(env, d < 0 ? "[-Infinity]" : "[Infinity]");
    if (d == 0 && std::signbit(d))
      return String(env, "[-0]");
    return value;
  }
  if (type == napi_string) {
    size_t bytes = 0;
    Check(napi_get_value_string_utf8(env, value, nullptr, 0, &bytes));
    if (bytes <= maxStringBytes && bytes <= textBudget) {
      textBudget -= bytes;
      return value;
    }
    const size_t keep = std::min<size_t>(std::min(maxStringBytes, textBudget), 256);
    const auto prefix = SafeBoundedString(env, value, keep);
    textBudget -= std::min(textBudget, prefix.size());
    return String(env, prefix + "...[truncated:" + std::to_string(bytes) + "]");
  }
  if (type == napi_bigint) {
    napi_value text;
    if (napi_coerce_to_string(env, value, &text) == napi_ok) {
      const auto str = SafeBoundedString(env, text, maxStringBytes);
      return String(env, str + "n");
    }
    ClearException(env);
    return String(env, "[BigInt]");
  }
  if (type == napi_symbol)
    return String(env, "[Symbol]");
  if (type == napi_function)
    return String(env, "[Function:" + SafeClassName(env, value, type) + "]");
  if (type != napi_object)
    return String(env, "[Other]");

  for (napi_value seen : visiting) {
    bool eq = false;
    if (napi_strict_equals(env, seen, value, &eq) == napi_ok && eq)
      return String(env, "[Circular]");
  }
  uint8_t *raw = nullptr;
  size_t byteLen = 0;
  std::string viewName;
  if (SafeBytesInfo(env, value, raw, byteLen, viewName)) {
    napi_value info = Object(env);
    SetText(env, info, "$type", viewName);
    SetNumber(env, info, "byteLength", static_cast<uint32_t>(std::min<size_t>(byteLen, 0xffffffffu)));
    const size_t preview = std::min<size_t>(byteLen, 32);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(preview * 2);
    for (size_t i = 0; i < preview; i++) {
      hex.push_back(kHex[raw[i] >> 4]);
      hex.push_back(kHex[raw[i] & 15]);
    }
    SetText(env, info, "previewHex", hex);
    return info;
  }
  bool isDate = false;
  if (napi_is_date(env, value, &isDate) == napi_ok && isDate) {
    double ms = 0;
    if (napi_get_date_value(env, value, &ms) == napi_ok && std::isfinite(ms)) {
      napi_value out = Object(env), num;
      SetText(env, out, "$type", "Date");
      Check(napi_create_double(env, ms, &num));
      Set(env, out, "ms", num);
      return out;
    }
    return String(env, "[Invalid Date]");
  }
  bool isPromise = false;
  if (napi_is_promise(env, value, &isPromise) == napi_ok && isPromise)
    return String(env, "[Promise]");
  bool isArray = false;
  Check(napi_is_array(env, value, &isArray));
  if (depth >= maxDepth) {
    if (isArray)
      return String(env, "[Array(" + std::to_string(ArraySize(env, value)) + ")]");
    return String(env, "[" + SafeClassName(env, value, type) + "]");
  }
  visiting.push_back(value);

  struct PopGuard {
    std::vector<napi_value> &v;

    ~PopGuard() { v.pop_back(); }
  } guard{visiting};

  if (isArray) {
    const uint32_t len = ArraySize(env, value);
    const uint32_t count = std::min(len, maxItems);
    napi_value out;
    Check(napi_create_array_with_length(env, count, &out));
    for (uint32_t i = 0; i < count; i++) {
      napi_value elem;
      Check(napi_get_element(env, value, i, &elem));
      Check(napi_set_element(env, out, i,
                             DumpValue(env, elem, maxDepth, maxKeys, maxItems, maxStringBytes, textBudget,
                                       visiting, depth + 1)));
    }
    return out;
  }
  napi_value out = Object(env);
  uint32_t count = 0;
  WalkPropertyDescriptors(
      env, value, true,
      [&](const std::string &name, uint32_t, const auto &describe) {
        if (count >= maxKeys || name.size() > textBudget)
          return false;
        const napi_value descriptor = describe();
        if (TypeOf(env, descriptor) == napi_undefined)
          return true;
        textBudget -= name.size();
        const napi_value propVal = DescriptorValue(env, descriptor);
        napi_value encoded = nullptr;
        if (propVal == nullptr) {
          const bool g = TypeOf(env, Get(env, descriptor, "get")) == napi_function;
          const bool s = TypeOf(env, Get(env, descriptor, "set")) == napi_function;
          encoded = String(env, std::string("[Accessor:") + (g ? "get" : "") + (g && s ? "/" : "") +
                                    (s ? "set" : "") + "]");
        } else {
          encoded = DumpValue(env, propVal, maxDepth, maxKeys, maxItems, maxStringBytes, textBudget, visiting,
                              depth + 1);
        }
        napi_property_descriptor prop{};
        prop.name = String(env, name);
        prop.value = encoded;
        prop.attributes =
            static_cast<napi_property_attributes>(napi_writable | napi_enumerable | napi_configurable);
        Check(napi_define_properties(env, out, 1, &prop));
        count++;
        return true;
      },
      1);
  return out;
}

} // namespace arkts
