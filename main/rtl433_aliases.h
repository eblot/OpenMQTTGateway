// rtl433_aliases.h
//
// Stable naming for rtl_433 sensors whose protocol assigns a random device id
// at every power-up (Nexus / FreeTec NC-7345 / NX-3980 / Solight TE82S /
// TFA 30.3209 temperature-humidity family).
//
// OpenMQTTGateway derives the MQTT topic, the Home Assistant device identifier
// and every entity unique_id from type/model/subtype/channel/id joined with "/"
// (see rtl_433_Callback() in gatewayRTL_433.cpp). The volatile "id" component
// is the only unstable part of all of that, so substituting a configured alias
// for that single component stabilises the topic, the device and every entity
// at once. All payload fields (temperature, humidity, battery_ok, rssi, ...)
// keep being discovered automatically -- no YAML needed.
//
// The table lives in ESP32 NVS (survives reboot and OTA) and is edited
// entirely over MQTT. There is deliberately no automatic re-aliasing: a sensor
// that appears with a new id stays unaliased until you say otherwise.

#pragma once

// Not <ArduinoJson.h> directly: ArduinoJson picks a configuration-dependent
// namespace (ARDUINOJSON_NAMESPACE in Namespace.hpp) from the macros already
// defined when it is first included, so pulling it in at a different point than
// the rest of the project would give this TU incompatible types and fail to
// link. TheengsCommon.h is what every other OMG module includes, in the same
// order, so it is the safe thing to lean on.
#include "TheengsCommon.h"

#define RTL433_ALIAS_NAMESPACE   "rtl433alias"
#define RTL433_ALIAS_MAX_NAME    32 // longest alias name accepted
#define RTL433_ALIAS_MAX_TRACKED 32 // unaliased devices remembered in RAM
#define RTL433_ALIAS_MAX_IGNORE  32 // longest ignore prefix accepted

// Load the alias table from NVS. Call once from setupRTL_433().
extern void setupRtl433Aliases();

// Build a table key for a (model, channel, id) triple, e.g. "Nexus-TH/1/236".
extern void rtl433AliasKey(char* out, size_t outLen, const char* model, int channel, int id);

// Copy the alias for (model, channel, id) into out and return true when one is
// configured. Returns false when the device is unknown or unaliased.
extern bool rtl433ResolveAlias(const char* model, int channel, int id, char* out, size_t outLen);

// Remember a device heard on the air, for the "unknown devices" listing.
extern void rtl433TrackDevice(const char* model, int channel, int id, int rssi);

// True when the (sanitized) model starts with a configured ignore prefix
// (case-insensitive). An ignored model is dropped at the source in
// rtl_433_Callback(): no tracking, no alias lookup, no MQTT publication and
// no HA discovery -- the data never reaches the broker at all.
extern bool rtl433IsModelIgnored(const char* model);

// MQTT command entry point. Understands alias_list, alias_unknown, alias_set,
// alias_del, alias_change, ignore_list, ignore_set and ignore_del; ignores any
// payload that does not carry one of those keys, so it is safe to call for
// every inbound message.
extern void handleRtl433AliasCommand(const char* topicOri, JsonObject& jsondata);