// rtl433_aliases.cpp -- see rtl433_aliases.h for the rationale.
//
// MQTT command surface (publish to the existing rtl_433 command topic,
// <base>/<gateway>/commands/MQTTtoRTL_433):
//
//   {"alias_list":1}
//   {"alias_unknown":1}
//   {"alias_unknown":{"model":"Nexus-TH"}}
//   {"alias_set":{"model":"Nexus-TH","channel":1,"id":236,"name":"living_room"}}
//   {"alias_set":{"model":"Nexus-TH","device":{"channel":1,"id":236},"name":"living_room"}}
//   {"alias_del":{"model":"Nexus-TH","channel":1,"id":236}}
//   {"alias_change":{"model":"Nexus-TH","from":{"channel":1,"id":236},"to":{"channel":1,"id":299}}}
//   {"alias_change":{"model":"Nexus-TH","from":{"channel":1,"id":236},"to":{"channel":2,"id":299},"name":"living_room"}}
//
// Ignore list: any packet whose (sanitized) model starts with a configured
// prefix (case-insensitive) is dropped at the source -- not tracked, not
// aliased, not published to MQTT, not discovered in HA:
//
//   {"ignore_list":1}
//   {"ignore_set":{"prefix":"Skylink"}}
//   {"ignore_del":{"prefix":"Skylink"}}
//
// A device is always the (channel, id) pair. The id alone is not an identity:
// it is regenerated at power-up and is only meaningful next to its channel, and
// a sensor may come back on a different channel after a battery swap. So
// "from"/"to" are pairs, not bare ids.
//
// Replies and state are published, retained, to <base>/<gateway>/aliases.

#include "rtl433_aliases.h"

#include <strings.h> // strncasecmp

#include "TheengsCommon.h"

// {"Nexus-TH/1/236":"living_room", ...}
static StaticJsonDocument<2048> aliasTable;
// {"ignored":["Skylink", ...]} -- model prefixes whose packets are dropped
static StaticJsonDocument<512> ignoreList;
static bool aliasTableReady = false;

// ArduinoJson 6 indexes, iterates and mutates objects, not documents.
static JsonObject table() { return aliasTable.as<JsonObject>(); }

// The ignore array lives under a member, not at the document root: the
// root-type checks below (as<JsonObjectConst>().isNull()) are the proven way
// to detect a document whose root is not what we expect.
static JsonArray ignoreArr() { return ignoreList.as<JsonObject>()["ignored"].as<JsonArray>(); }

struct TrackedDevice {
  char model[24];
  int channel;
  int id;
  int rssi;
  unsigned long lastSeen;
};
static TrackedDevice tracked[RTL433_ALIAS_MAX_TRACKED];
static int trackedCount = 0;

static const char* aliasTopic() {
  static String topic;
  topic = String(mqtt_topic) + String(gateway_name) + "/aliases";
  return topic.c_str();
}

static void respond(String payload, bool retain = true) {
  pubMQTT(aliasTopic(), payload.c_str(), retain);
}

static void respondError(const char* code, const char* detail) {
  StaticJsonDocument<384> doc;
  doc["ok"] = false;
  doc["fw"] = OMG_VERSION;
  doc["error"] = code;
  if (detail != nullptr) doc["detail"] = detail;
  String out;
  serializeJson(doc, out);
  respond(out, false); // errors are transient, do not clobber retained state
}

// An alias ends up inside an MQTT topic and a Home Assistant entity id, so keep
// it to characters that are always safe in both places.
static bool validAliasName(const char* s) {
  if (s == nullptr || s[0] == '\0') return false;
  for (size_t i = 0; s[i] != '\0'; i++) {
    const char c = s[i];
    if (!(islower((int)c) || isdigit((int)c) || c == '_' || c == '-')) return false;
  }
  return strlen(s) < RTL433_ALIAS_MAX_NAME;
}

// An ignore prefix ends up inside a log message and an NVS string, so keep it
// to printable ASCII of a sane length.
static bool validIgnorePrefix(const char* s) {
  if (s == nullptr || s[0] == '\0') return false;
  for (size_t i = 0; s[i] != '\0'; i++) {
    const unsigned char c = (unsigned char)s[i];
    if (c < 0x20 || c >= 0x7f) return false;
  }
  return strlen(s) < RTL433_ALIAS_MAX_IGNORE;
}

void rtl433AliasKey(char* out, size_t outLen, const char* model, int channel, int id) {
  snprintf(out, outLen, "%s/%d/%d", (model != nullptr) ? model : "?", channel, id);
}

void setupRtl433Aliases() {
  // A read-only NVS open FAILS when the namespace does not exist yet (first
  // boot, nothing ever saved). That is not fatal: fall back to an empty table
  // instead of leaving the document with a null root, on which every later
  // insert (t[key] = name) is a silent no-op.
  String stored = "{}";
  if (preferences.begin(RTL433_ALIAS_NAMESPACE, true)) {
    stored = preferences.getString("table", "{}");
    preferences.end();
  } else {
    THEENGS_LOG_NOTICE(F("[alias] NVS namespace not openable yet, starting empty" CR));
  }

  const DeserializationError err = deserializeJson(aliasTable, stored.c_str());
  // The root MUST be a JSON object. A fresh document, a deserialized "null"
  // (which the old boot path could persist) or a cleared document all leave a
  // null root; mutations on it are silently dropped. Repair to "{}".
  const bool rootBad = aliasTable.as<JsonObjectConst>().isNull();
  if (err || rootBad) {
    THEENGS_LOG_ERROR(F("[alias] stored table unusable (%s, rootNull=%d, raw='%s'), resetting empty" CR),
                      err.c_str(), (int)rootBad, stored.substring(0, 48).c_str());
    deserializeJson(aliasTable, "{}");
  }

  // Ignore list: same defensive load. The stored shape is
  // {"ignored":["prefix",...]}; anything else (missing member, non-array
  // member, unparsable, null root) resets to an empty list.
  String igStored = "{\"ignored\":[]}";
  if (preferences.begin(RTL433_ALIAS_NAMESPACE, true)) {
    igStored = preferences.getString("ignore", "{\"ignored\":[]}");
    preferences.end();
  }
  const DeserializationError igErr = deserializeJson(ignoreList, igStored.c_str());
  const bool igBad = ignoreList.as<JsonObjectConst>().isNull() ||
                     !ignoreList.as<JsonObject>().containsKey("ignored") ||
                     !ignoreList.as<JsonObject>()["ignored"].is<JsonArray>();
  if (igErr || igBad) {
    THEENGS_LOG_ERROR(F("[alias] stored ignore list unusable (%s, raw='%s'), resetting empty" CR),
                      igErr.c_str(), igStored.substring(0, 48).c_str());
    deserializeJson(ignoreList, "{\"ignored\":[]}");
  }

  aliasTableReady = true;

  THEENGS_LOG_NOTICE(F("[alias] loaded %d alias(es) from NVS" CR), (int)table().size());
  THEENGS_LOG_NOTICE(F("[alias] loaded %d ignore prefix(es) from NVS" CR), (int)ignoreArr().size());
}

static void saveAliasTable() {
  if (!preferences.begin(RTL433_ALIAS_NAMESPACE, false)) {
    THEENGS_LOG_ERROR(F("[alias] cannot open NVS for write" CR));
    return;
  }
  // Never persist a null root: "null" deserializes cleanly and would keep the
  // table permanently un-mutable across reboots (the old self-perpetuating bug).
  String buf = "{}";
  if (!aliasTable.as<JsonObjectConst>().isNull()) {
    buf = "";
    serializeJson(aliasTable, buf);
    if (buf.length() == 0 || buf == "null") buf = "{}";
  }
  preferences.putString("table", buf);
  preferences.end();
}

static void saveIgnoreList() {
  if (!preferences.begin(RTL433_ALIAS_NAMESPACE, false)) {
    THEENGS_LOG_ERROR(F("[alias] cannot open NVS for write (ignore list)" CR));
    return;
  }
  // Same rule as the alias table: never persist a shape we cannot reload.
  String buf = "{\"ignored\":[]}";
  if (!ignoreList.as<JsonObjectConst>().isNull()) {
    buf = "";
    serializeJson(ignoreList, buf);
    if (buf.length() == 0 || buf == "null") buf = "{\"ignored\":[]}";
  }
  preferences.putString("ignore", buf);
  preferences.end();
}

static bool tableHas(const char* key) {
  return aliasTableReady && table().containsKey(key);
}

bool rtl433ResolveAlias(const char* model, int channel, int id, char* out, size_t outLen) {
  if (!aliasTableReady || out == nullptr || outLen == 0) return false;
  char key[56];
  rtl433AliasKey(key, sizeof(key), model, channel, id);
  const JsonObject t = table();
  if (!t.containsKey(key)) return false;
  const char* name = t[key].as<const char*>();
  if (name == nullptr) return false;
  strlcpy(out, name, outLen);
  return true;
}

void rtl433TrackDevice(const char* model, int channel, int id, int rssi) {
  for (int i = 0; i < trackedCount; i++) {
    if (tracked[i].channel == channel && tracked[i].id == id && strcmp(tracked[i].model, model) == 0) {
      tracked[i].lastSeen = millis();
      tracked[i].rssi = rssi;
      return;
    }
  }
  if (trackedCount >= RTL433_ALIAS_MAX_TRACKED) return;
  TrackedDevice& d = tracked[trackedCount];
  strlcpy(d.model, (model != nullptr) ? model : "?", sizeof(d.model));
  d.channel = channel;
  d.id = id;
  d.rssi = rssi;
  d.lastSeen = millis();
  trackedCount++;
}

bool rtl433IsModelIgnored(const char* model) {
  if (!aliasTableReady || model == nullptr) return false;
  for (JsonVariant v : ignoreArr()) {
    if (!v.is<const char*>()) continue;
    const char* pfx = v.as<const char*>();
    // Case-insensitive prefix match against the sanitized model (the same
    // string that ends up in the MQTT topic, so prefixes are typed the way
    // they appear on the wire).
    if (pfx[0] != '\0' && strncasecmp(model, pfx, strlen(pfx)) == 0) return true;
  }
  return false;
}

static void publishUnknown(const char* modelFilter) {
  StaticJsonDocument<2048> doc;
  JsonArray arr = doc.createNestedArray("unknown");
  for (int i = 0; i < trackedCount; i++) {
    if (modelFilter != nullptr && strcmp(tracked[i].model, modelFilter) != 0) continue;
    char key[56];
    rtl433AliasKey(key, sizeof(key), tracked[i].model, tracked[i].channel, tracked[i].id);
    if (tableHas(key)) continue; // already aliased
    JsonObject e = arr.createNestedObject();
    e["model"] = tracked[i].model;
    e["channel"] = tracked[i].channel;
    e["id"] = tracked[i].id;
    e["rssi"] = tracked[i].rssi;
    e["age_s"] = (unsigned long)((millis() - tracked[i].lastSeen) / 1000UL);
  }
  doc["ok"] = true;
  doc["fw"] = OMG_VERSION; // feature marker: the answering build carries the alias patch
  String out;
  serializeJson(doc, out);
  respond(out);
}

static void publishIgnore() {
  StaticJsonDocument<512> doc;
  doc["ok"] = true;
  doc["fw"] = OMG_VERSION; // feature marker: the answering build carries the ignore patch
  JsonArray arr = doc.createNestedArray("ignored");
  for (JsonVariant v : ignoreArr())
    if (v.is<const char*>()) arr.add(v.as<const char*>());
  String out;
  serializeJson(doc, out);
  respond(out);
}

static void publishTable() {
  StaticJsonDocument<2048> doc;
  doc["ok"] = true;
  doc["fw"] = OMG_VERSION; // feature marker: the answering build carries the alias patch
  JsonArray arr = doc.createNestedArray("aliases");
  for (JsonPair kv : table()) {
    JsonObject e = arr.createNestedObject();
    // "Nexus-TH/1/236" -> also hand back the pair itself, so it can be pasted
    // straight into an alias_change "from" without re-reading the raw key.
    const String key = kv.key().c_str();
    const int slash = key.lastIndexOf('/');
    const int slash2 = (slash > 0) ? key.lastIndexOf('/', slash - 1) : -1;
    e["key"] = key;
    if (slash2 >= 0 && slash > slash2) {
      JsonObject dev = e.createNestedObject("device");
      dev["model"] = key.substring(0, slash2);
      dev["channel"] = key.substring(slash2 + 1, slash).toInt();
      dev["id"] = key.substring(slash + 1).toInt();
    }
    e["name"] = kv.value().as<const char*>();
  }
  String out;
  serializeJson(doc, out);
  respond(out);
}

static bool readModel(JsonObject& obj, char* model, size_t modelLen) {
  if (!obj.containsKey("model") || !obj["model"].is<const char*>()) {
    respondError("missing_model", "expected a string \"model\"");
    return false;
  }
  strlcpy(model, obj["model"].as<const char*>(), modelLen);
  return true;
}

// Read a device, i.e. a (channel, id) pair. Accepted either flat in src, or
// nested under key so that one command can carry several devices
// ("from"/"to"). A bare id is never accepted: the id alone is not an identity.
static bool readPair(JsonObject& src, const char* key, int* channel, int* id, const char* missing) {
  JsonObject pair;
  if (key == nullptr) {
    key = src.containsKey("device") ? "device" : nullptr;
  }
  if (key != nullptr) {
    if (!src.containsKey(key)) {
      respondError("missing_device", missing);
      return false;
    }
    if (!src[key].is<JsonObject>()) {
      respondError("bad_device", "a device is {\"channel\":c,\"id\":i}, not a bare id");
      return false;
    }
    pair = src[key].as<JsonObject>();
  } else {
    pair = src;
  }
  if (!pair.containsKey("channel") || !pair["channel"].is<int>() ||
      !pair.containsKey("id") || !pair["id"].is<int>()) {
    respondError("bad_device", "a device needs integer \"channel\" and \"id\"");
    return false;
  }
  *channel = pair["channel"].as<int>();
  *id = pair["id"].as<int>();
  return true;
}

void handleRtl433AliasCommand(const char* topicOri, JsonObject& jsondata) {
  (void)topicOri;
  if (!aliasTableReady) setupRtl433Aliases();
  // Self-heal: a null root makes every insert a silent no-op (probed against
  // the bundled ArduinoJson: subscript-assign on a non-object root drops the
  // write without any error). Repair before dispatching any command.
  if (aliasTable.as<JsonObjectConst>().isNull()) {
    THEENGS_LOG_ERROR(F("[alias] table root not an object at command time, resetting" CR));
    deserializeJson(aliasTable, "{}");
  }
  // Same defensive check for the ignore list: root must be an object carrying
  // an "ignored" array; anything else resets to empty.
  if (ignoreList.as<JsonObjectConst>().isNull() ||
      !ignoreList.as<JsonObject>().containsKey("ignored") ||
      !ignoreList.as<JsonObject>()["ignored"].is<JsonArray>()) {
    THEENGS_LOG_ERROR(F("[alias] ignore list unusable at command time, resetting" CR));
    deserializeJson(ignoreList, "{\"ignored\":[]}");
  }

  // ---- alias_list -------------------------------------------------------
  if (jsondata.containsKey("alias_list")) {
    publishTable();
    return;
  }

  // ---- alias_unknown ----------------------------------------------------
  if (jsondata.containsKey("alias_unknown")) {
    const char* filter = nullptr;
    if (jsondata["alias_unknown"].is<JsonObject>() &&
        jsondata["alias_unknown"]["model"].is<const char*>()) {
      filter = jsondata["alias_unknown"]["model"].as<const char*>();
    }
    publishUnknown(filter);
    return;
  }

  // ---- alias_set --------------------------------------------------------
  if (jsondata.containsKey("alias_set")) {
    JsonObject a = jsondata["alias_set"];
    char model[24], name[RTL433_ALIAS_MAX_NAME];
    int channel, id;
    if (!readModel(a, model, sizeof(model))) return;
    if (!readPair(a, nullptr, &channel, &id, "alias_set needs a device {\"channel\":c,\"id\":i}")) return;
    if (!a.containsKey("name") || !a["name"].is<const char*>() ||
        !validAliasName(a["name"].as<const char*>())) {
      respondError("bad_name", "expected \"name\" of [a-z0-9_-]");
      return;
    }
    strlcpy(name, a["name"].as<const char*>(), sizeof(name));
    char key[56];
    rtl433AliasKey(key, sizeof(key), model, channel, id);
    const JsonObject t = table();
    t[key] = name;
    saveAliasTable();
    THEENGS_LOG_NOTICE(F("[alias] %s -> %s" CR), key, name);
    publishTable();
    return;
  }

  // ---- alias_del --------------------------------------------------------
  if (jsondata.containsKey("alias_del")) {
    JsonObject a = jsondata["alias_del"];
    char model[24];
    int channel, id;
    if (!readModel(a, model, sizeof(model))) return;
    if (!readPair(a, nullptr, &channel, &id, "alias_del needs a device {\"channel\":c,\"id\":i}")) return;
    char key[56];
    rtl433AliasKey(key, sizeof(key), model, channel, id);
    const JsonObject t = table();
    if (!t.containsKey(key)) {
      respondError("no_such_alias", key);
      return;
    }
    t.remove(key);
    saveAliasTable();
    THEENGS_LOG_NOTICE(F("[alias] removed %s" CR), key);
    publishTable();
    return;
  }

  // ---- alias_change -----------------------------------------------------
  // Moves an alias onto a new device id, which is what a battery swap does.
  // "name" is optional: omit it and the existing name is carried over.
  if (jsondata.containsKey("alias_change")) {
    JsonObject a = jsondata["alias_change"];
    char model[24];
    int fromChannel, fromId, toChannel, toId;
    if (!readModel(a, model, sizeof(model))) return;
    if (!readPair(a, "from", &fromChannel, &fromId, "alias_change needs a \"from\" device")) return;
    if (!readPair(a, "to", &toChannel, &toId, "alias_change needs a \"to\" device")) return;

    char oldKey[56], newKey[56];
    rtl433AliasKey(oldKey, sizeof(oldKey), model, fromChannel, fromId);
    rtl433AliasKey(newKey, sizeof(newKey), model, toChannel, toId);

    const JsonObject t = table();
    if (!t.containsKey(oldKey)) {
      respondError("no_such_alias", oldKey);
      return;
    }
    if (t.containsKey(newKey)) {
      respondError("target_taken", newKey);
      return;
    }

    char name[RTL433_ALIAS_MAX_NAME];
    if (a.containsKey("name") && a["name"].is<const char*>()) {
      if (!validAliasName(a["name"].as<const char*>())) {
        respondError("bad_name", "expected \"name\" of [a-z0-9_-]");
        return;
      }
      strlcpy(name, a["name"].as<const char*>(), sizeof(name));
    } else {
      strlcpy(name, t[oldKey].as<const char*>(), sizeof(name));
    }

    t[newKey] = name;
    t.remove(oldKey);
    saveAliasTable();
    THEENGS_LOG_NOTICE(F("[alias] moved %s -> %s (%s)" CR), oldKey, newKey, name);
    publishTable();
    return;
  }

  // ---- ignore_list ------------------------------------------------------
  if (jsondata.containsKey("ignore_list")) {
    publishIgnore();
    return;
  }

  // ---- ignore_set -------------------------------------------------------
  // Adds a model prefix to the ignore list (idempotent: re-adding an existing
  // prefix is a no-op, not an error).
  if (jsondata.containsKey("ignore_set")) {
    JsonObject a = jsondata["ignore_set"];
    char prefix[RTL433_ALIAS_MAX_IGNORE];
    if (!a.containsKey("prefix") || !a["prefix"].is<const char*>() ||
        !validIgnorePrefix(a["prefix"].as<const char*>())) {
      respondError("bad_prefix", "expected \"prefix\": 1..31 chars of printable ASCII");
      return;
    }
    strlcpy(prefix, a["prefix"].as<const char*>(), sizeof(prefix));
    JsonArray arr = ignoreArr();
    bool already = false;
    for (JsonVariant v : arr)
      if (v.is<const char*>() && strcmp(prefix, v.as<const char*>()) == 0) already = true;
    if (!already) {
      arr.add(prefix);
      saveIgnoreList();
      THEENGS_LOG_NOTICE(F("[alias] ignoring models starting with '%s'" CR), prefix);
    }
    publishIgnore();
    return;
  }

  // ---- ignore_del --------------------------------------------------------
  // Removes an exact stored prefix (not a prefix-of-a-prefix).
  if (jsondata.containsKey("ignore_del")) {
    JsonObject a = jsondata["ignore_del"];
    char prefix[RTL433_ALIAS_MAX_IGNORE];
    if (!a.containsKey("prefix") || !a["prefix"].is<const char*>() ||
        !validIgnorePrefix(a["prefix"].as<const char*>())) {
      respondError("bad_prefix", "expected \"prefix\": 1..31 chars of printable ASCII");
      return;
    }
    strlcpy(prefix, a["prefix"].as<const char*>(), sizeof(prefix));
    JsonArray arr = ignoreArr();
    int idx = -1;
    bool found = false;
    for (JsonVariant v : arr) {
      idx++;
      if (v.is<const char*>() && strcmp(prefix, v.as<const char*>()) == 0) {
        found = true;
        break;
      }
    }
    if (!found) {
      respondError("no_such_ignore", prefix);
      return;
    }
    arr.remove(idx);
    saveIgnoreList();
    THEENGS_LOG_NOTICE(F("[alias] no longer ignoring '%s'" CR), prefix);
    publishIgnore();
    return;
  }
}