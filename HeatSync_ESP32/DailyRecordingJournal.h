#pragma once
#include <ArduinoJson.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>

// Host-testable journal using the ESP32's mounted /spiffs VFS. Two checksummed
// slots retain the last committed state if power fails during the next write.
// The checksum detects accidental corruption; authentication remains HTTPS.
class HeatSyncDailyJournal {
  static constexpr size_t MAX_BYTES = 131072, MAX_PENDING = 64;
  static constexpr int64_t MAX_AGE = 7LL * 86400;
  struct Header { uint32_t magic; uint64_t generation; uint32_t length, checksum; };
  struct Slot { bool exists = false, valid = false; Header header{}; };
  struct Plan { std::string key, binding, uri, outdoor; int64_t midnight, start, end; };
  struct Outside { std::string uri, value; int64_t at; };
  struct Reader {
    FILE *file;
    int read() { return std::fgetc(file); }
    size_t readBytes(char *buffer, size_t count) { return std::fread(buffer, 1, count, file); }
  };
  struct Writer {
    FILE *file; uint32_t checksum = 2166136261U; size_t length = 0; bool failed = false;
    size_t write(uint8_t value) { return write(&value, 1); }
    size_t write(const uint8_t *bytes, size_t size) {
      if (failed || size > MAX_BYTES - length || std::fwrite(bytes, 1, size, file) != size) { failed = true; return 0; }
      for (size_t i = 0; i < size; ++i) checksum = (checksum ^ bytes[i]) * 16777619U;
      length += size; return size;
    }
  };
  std::string prefix_, scope_, error_, warning_, metadata_, revision_;
  uint64_t generation_ = 0;
  bool ready_ = false;
  size_t pendingCount_ = 0;
  std::vector<Plan> plans_;
  std::vector<Outside> outside_;
  std::set<std::string> pending_, completed_;

  std::string path(unsigned slot) const { return prefix_ + std::to_string(slot); }
  bool initialized() const {
    FILE *file = std::fopen((prefix_ + "ready").c_str(), "rb"); if (!file) return false;
    char magic[4]{}; const bool valid = std::fread(magic, 1, 4, file) == 4 && std::string(magic, 4) == "HDJ1";
    std::fclose(file); return valid;
  }
  bool markInitialized() {
    FILE *file = std::fopen((prefix_ + "ready").c_str(), "wb"); if (!file) return false;
    bool ok = std::fwrite("HDJ1", 1, 4, file) == 4 && std::fflush(file) == 0 && ::fsync(::fileno(file)) == 0;
    if (std::fclose(file)) ok = false;
    return ok && initialized();
  }
  static bool hex(const std::string &text) {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
  }
  static bool uri(const std::string &text) {
    size_t i = 0;
    for (unsigned group = 0; group < 5; ++group) {
      if (i >= text.size() || text[i++] != '/') return false;
      size_t first = i;
      while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i;
      if (i == first || i - first > 10) return false;
    }
    return i == text.size();
  }
  static bool stamp(JsonVariantConst value, int64_t &result) {
    if (value.is<bool>() || !value.is<int64_t>()) return false;
    result = value.as<int64_t>(); return result > 0;
  }
  static bool decimal(JsonVariantConst value, double &result) {
    if (value.isNull() || value.is<bool>() || (!value.is<const char *>() && !value.is<double>() && !value.is<int64_t>())) return false;
    std::string text = value.as<std::string>();
    if (text.size() > 256) return false;
    for (const std::string &mark : {std::string("\xc2\xa0"), std::string("\xe2\x80\xaf")}) {
      size_t pos; while ((pos = text.find(mark)) != std::string::npos) text.replace(pos, mark.size(), " ");
    }
    const size_t first = text.find_first_not_of(" \t\r\n"), last = text.find_last_not_of(" \t\r\n");
    if (first == std::string::npos) return false;
    text = text.substr(first, last - first + 1);
    const size_t comma = text.find(',');
    if (comma != std::string::npos) {
      if (text.find(',', comma + 1) != std::string::npos) return false;
      if (text.find('.') != std::string::npos) {
        size_t pos = text[0] == '+' || text[0] == '-' ? 1 : 0, digits = 0;
        while (pos < comma && text[pos] >= '0' && text[pos] <= '9') { ++pos; ++digits; }
        if (digits < 1 || digits > 3) return false;
        while (pos < comma) {
          if (text[pos++] != '.') return false;
          for (unsigned n = 0; n < 3; ++n) if (pos >= comma || text[pos] < '0' || text[pos++] > '9') return false;
        }
        if (comma + 1 >= text.size()) return false;
        for (size_t n = comma + 1; n < text.size(); ++n) if (text[n] < '0' || text[n] > '9') return false;
      }
      text.erase(std::remove(text.begin(), text.end(), '.'), text.end());
      std::replace(text.begin(), text.end(), ',', '.');
    }
    size_t pos = text[0] == '+' || text[0] == '-' ? 1 : 0, digits = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') { ++pos; ++digits; }
    if (pos < text.size() && text[pos] == '.') {
      ++pos; size_t fraction = pos;
      while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') { ++pos; ++digits; }
      if (fraction == pos) return false;
    }
    if (!digits) return false;
    if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
      ++pos; if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) ++pos;
      size_t exponent = pos;
      while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') ++pos;
      if (exponent == pos) return false;
    }
    if (pos != text.size()) return false;
    result = std::strtod(text.c_str(), nullptr); return std::isfinite(result);
  }
  static bool sample(JsonObjectConst value, int64_t now, JsonObject result) {
    if (!uri(value["uri"].as<std::string>())) return false;
    int64_t start, end;
    if (!stamp(value["observedStartAt"], start) || !stamp(value["observedAt"], end) || start > end || end - start > 120 || end > now + 30 || end < now - MAX_AGE) return false;
    for (const char *key : {"strValue", "raw", "rawValue"}) if (value[key].is<const char *>() && value[key].as<std::string>().size() > 120) return false;
    double number, raw, scale, places;
    if (!decimal(value["strValue"], number)) return false;
    const bool hasScale = decimal(value["scaleFactor"], scale);
    if (hasScale && scale <= 0) return false;
    if (hasScale && decimal(value["raw"].isNull() ? value["rawValue"] : value["raw"], raw)) {
      double tolerance = std::max(.000001, std::abs(number) * .000001);
      if (decimal(value["decPlaces"], places)) tolerance = .500001 * std::pow(10., -std::max(0., std::min(9., std::trunc(places))));
      if (!std::isfinite(raw / scale) || std::abs(raw / scale - number) > tolerance) return false;
    }
    result["uri"] = value["uri"]; result["observedStartAt"] = start; result["observedAt"] = end;
    for (const char *key : {"strValue", "raw", "rawValue", "scaleFactor", "decPlaces"}) {
      if (!value[key].isNull() && !(std::string(key) == "rawValue" && !value["raw"].isNull())) result[key].set(value[key]);
    }
    result["unit"] = value["unit"].as<std::string>().substr(0, 40);
    return true;
  }
  static bool temperature(JsonObjectConst value) {
    std::string unit = value["unit"].as<std::string>();
    size_t pos; while ((pos = unit.find("\xc2\xb0")) != std::string::npos) unit.erase(pos, 2);
    unit.erase(std::remove(unit.begin(), unit.end(), ' '), unit.end());
    std::transform(unit.begin(), unit.end(), unit.begin(), [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; });
    return unit == "c" || unit == "f" || unit == "k" || unit == "celsius" || unit == "fahrenheit";
  }
  static bool normalizePlan(JsonObjectConst input, JsonObject output, int64_t now, bool futureBound) {
    if (input["version"].is<bool>() || input["version"].as<int>() != 1 || !input["bindings"].is<JsonArrayConst>() || !input["plans"].is<JsonArrayConst>()) return false;
    const JsonArrayConst bindings = input["bindings"], plans = input["plans"];
    if (bindings.size() > 32 || plans.size() > 64) return false;
    std::set<std::string> allowed;
    output["version"] = 1;
    if (hex(input["revision"].as<std::string>())) output["revision"].set(input["revision"]);
    JsonArray targetBindings = output["bindings"].to<JsonArray>(), targetPlans = output["plans"].to<JsonArray>();
    for (JsonVariantConst b : bindings) { std::string key = b.as<std::string>(); if (!hex(key)) return false; allowed.insert(key); targetBindings.add(key); }
    for (JsonObjectConst p : plans) {
      if (!hex(p["key"].as<std::string>()) || !allowed.count(p["binding"].as<std::string>()) || !uri(p["uri"].as<std::string>())) return false;
      if (!p["outdoorURI"].isNull() && !uri(p["outdoorURI"].as<std::string>())) return false;
      int64_t midnight, start, end;
      if (!stamp(p["dayStartAt"], midnight) || !stamp(p["startAt"], start) || !stamp(p["endAt"], end) || midnight > start || start >= end || end - midnight > 2 * 86400 || (futureBound && end > now + 3 * 86400)) return false;
      if (futureBound && end <= now) continue;
      JsonObject target = targetPlans.add<JsonObject>();
      for (const char *key : {"key", "binding", "uri", "outdoorURI", "dayStartAt", "startAt", "endAt"}) target[key].set(p[key]);
    }
    return !output.isNull();
  }
  Slot probe(unsigned index) const {
    Slot result; FILE *file = std::fopen(path(index).c_str(), "rb"); if (!file) return result;
    result.exists = true;
    if (std::fread(&result.header, sizeof(Header), 1, file) == 1 && result.header.magic == 0x48444a31U && result.header.length <= MAX_BYTES && result.header.length > 0) {
      uint32_t sum = 2166136261U; size_t total = 0; uint8_t buffer[512]; size_t size;
      while ((size = std::fread(buffer, 1, sizeof(buffer), file)) > 0 && total <= MAX_BYTES) {
        for (size_t i = 0; i < size; ++i) sum = (sum ^ buffer[i]) * 16777619U;
        total += size;
      }
      result.valid = !std::ferror(file) && total == result.header.length && sum == result.header.checksum;
    }
    std::fclose(file); return result;
  }
  void empty(JsonDocument &document) {
    document.clear(); document["version"] = 1; document["scope"] = scope_;
    JsonObject plan = document["plan"].to<JsonObject>(); plan["version"] = 1;
    plan["bindings"].to<JsonArray>(); plan["plans"].to<JsonArray>();
    document["pending"].to<JsonArray>(); document["completed"].to<JsonObject>();
  }
  bool load(JsonDocument &document) {
    const Slot slots[2] = {probe(0), probe(1)};
    if (!slots[0].valid && !slots[1].valid) {
      FILE *marker = std::fopen((prefix_ + "ready").c_str(), "rb");
      const bool wasInitialized = marker != nullptr; if (marker) std::fclose(marker);
      if (wasInitialized) { error_ = "daily_buffer_unavailable"; return false; }
      empty(document); return true;
    }
    const unsigned selected = slots[1].valid && (!slots[0].valid || slots[1].header.generation > slots[0].header.generation) ? 1 : 0;
    generation_ = slots[selected].header.generation;
    FILE *file = std::fopen(path(selected).c_str(), "rb");
    if (!file || std::fseek(file, sizeof(Header), SEEK_SET)) { if (file) std::fclose(file); error_ = "daily_buffer_unavailable"; return false; }
    Reader reader{file}; const auto failure = deserializeJson(document, reader); std::fclose(file);
    if (failure || document["version"].as<int>() != 1 || !document["scope"].is<const char *>()) { error_ = "daily_buffer_unavailable"; return false; }
    if (document["scope"].as<std::string>() != scope_) { empty(document); return true; }
    JsonDocument normalized;
    if (!normalizePlan(document["plan"], normalized.to<JsonObject>(), 0, false) || !document["pending"].is<JsonArray>() || !document["completed"].is<JsonObject>() || document["pending"].size() > MAX_PENDING || document["completed"].size() > 64) { error_ = "daily_buffer_unavailable"; return false; }
    std::set<std::string> allowed;
    for (JsonVariantConst binding : normalized["bindings"].as<JsonArrayConst>()) allowed.insert(binding.as<std::string>());
    for (JsonObjectConst entry : document["pending"].as<JsonArrayConst>()) {
      if (!hex(entry["key"].as<std::string>()) || !allowed.count(entry["binding"].as<std::string>()) || !entry["values"].is<JsonArrayConst>() || entry["values"].size() < 1 || entry["values"].size() > 2 || !entry["endAt"].is<int64_t>()) { error_ = "daily_buffer_unavailable"; return false; }
      for (JsonObjectConst value : entry["values"].as<JsonArrayConst>()) {
        JsonDocument checked; if (!sample(value, value["observedAt"].as<int64_t>(), checked.to<JsonObject>())) { error_ = "daily_buffer_unavailable"; return false; }
      }
    }
    for (JsonPairConst pair : document["completed"].as<JsonObjectConst>()) if (!hex(pair.key().c_str()) || !pair.value().is<int64_t>()) { error_ = "daily_buffer_unavailable"; return false; }
    return true;
  }
  void cache(JsonDocument &document) {
    metadata_.clear(); serializeJson(document["plan"], metadata_); plans_.clear(); pending_.clear(); completed_.clear();
    revision_ = document["plan"]["revision"].as<std::string>();
    for (JsonObjectConst p : document["plan"]["plans"].as<JsonArrayConst>()) plans_.push_back({p["key"].as<std::string>(), p["binding"].as<std::string>(), p["uri"].as<std::string>(), p["outdoorURI"].isNull() ? "" : p["outdoorURI"].as<std::string>(), p["dayStartAt"].as<int64_t>(), p["startAt"].as<int64_t>(), p["endAt"].as<int64_t>()});
    for (JsonObjectConst p : document["pending"].as<JsonArrayConst>()) pending_.insert(p["key"].as<std::string>());
    for (JsonPairConst pair : document["completed"].as<JsonObjectConst>()) completed_.insert(pair.key().c_str());
    pendingCount_ = pending_.size();
    if (pendingCount_ < MAX_PENDING) warning_.clear();
  }
  bool save(JsonDocument &document) {
    if (generation_ == std::numeric_limits<uint64_t>::max()) { error_ = "daily_buffer_unavailable"; return false; }
    Header header{}; header.magic = 0x48444a31U; header.generation = generation_ + 1;
    const unsigned slot = header.generation % 2;
    FILE *file = std::fopen(path(slot).c_str(), "wb");
    if (!file) { error_ = "daily_buffer_unavailable"; return false; }
    Header incomplete{};
    bool ok = std::fwrite(&incomplete, sizeof(Header), 1, file) == 1;
    Writer writer{file}; if (ok) serializeJson(document, writer);
    header.length = writer.length; header.checksum = writer.checksum;
    ok = ok && !writer.failed && writer.length > 0 && !document.overflowed() && std::fseek(file, 0, SEEK_SET) == 0 && std::fwrite(&header, sizeof(Header), 1, file) == 1 && std::fflush(file) == 0 && ::fsync(::fileno(file)) == 0;
    if (std::fclose(file)) ok = false;
    const Slot verified = probe(slot);
    if (!ok || !verified.valid || verified.header.generation != header.generation) { error_ = "daily_buffer_unavailable"; return false; }
    generation_ = header.generation; cache(document); return true;
  }
  bool prune(JsonDocument &document, int64_t now) {
    bool dirty = false; std::set<std::string> bindings;
    for (JsonVariantConst b : document["plan"]["bindings"].as<JsonArrayConst>()) bindings.insert(b.as<std::string>());
    JsonArray pending = document["pending"];
    for (size_t i = pending.size(); i > 0; --i) {
      JsonObjectConst p = pending[i - 1];
      if (!bindings.count(p["binding"].as<std::string>()) || (now >= 1704067200LL && p["values"][0]["observedAt"].as<int64_t>() < now - MAX_AGE)) { pending.remove(i - 1); dirty = true; }
    }
    JsonObject done = document["completed"];
    std::vector<std::string> expired;
    for (JsonPair pair : done) if (pair.value().as<int64_t>() <= now) expired.push_back(pair.key().c_str());
    for (const std::string &key : expired) { done.remove(key); dirty = true; }
    return dirty;
  }
public:
  explicit HeatSyncDailyJournal(std::string prefix) : prefix_(std::move(prefix)) {}
  bool begin(const std::string &scope) {
    if (ready_ && scope == scope_) return error_.empty();
    scope_ = scope; error_.clear(); warning_.clear(); generation_ = 0; outside_.clear();
    plans_.clear(); pending_.clear(); completed_.clear(); pendingCount_ = 0;
    JsonDocument document; ready_ = true;
    if (!load(document)) return false;
    // No captured value is accepted before a recoverable baseline exists.
    // An interrupted very first baseline has no marker and can safely restart.
    if (!initialized()) {
      if (!generation_ && !save(document)) return false;
      if (!markInitialized()) { error_ = "daily_buffer_unavailable"; return false; }
    }
    cache(document); return true;
  }
  const std::string &error() const { return error_; }
  const std::string &diagnostic() const { return error_.empty() ? warning_ : error_; }
  size_t pendingCount() const { return pendingCount_; }
  const std::string &revision() const { return revision_; }
  bool acknowledge(JsonArrayConst receipts, int64_t now) {
    bool relevant = false;
    for (JsonVariantConst key : receipts) if (pending_.count(key.as<std::string>())) relevant = true;
    if (!relevant) return true;
    JsonDocument metadata;
    if (deserializeJson(metadata, metadata_)) return false;
    return update(metadata.as<JsonObjectConst>(), receipts, now);
  }
  bool update(JsonObjectConst plan, JsonArrayConst receipts, int64_t now) {
    if (!ready_ || !error_.empty()) return false;
    JsonDocument normalized;
    if (!normalizePlan(plan, normalized.to<JsonObject>(), now, true) || normalized.overflowed()) return false;
    std::string text; serializeJson(normalized, text);
    bool hasReceipt = false;
    for (JsonVariantConst key : receipts) if (pending_.count(key.as<std::string>())) hasReceipt = true;
    if (text == metadata_ && !hasReceipt) return true;
    JsonDocument document; if (!load(document)) return false;
    document["plan"].set(normalized);
    std::set<std::string> accepted; for (JsonVariantConst key : receipts) if (hex(key.as<std::string>())) accepted.insert(key.as<std::string>());
    JsonArray pending = document["pending"]; JsonObject done = document["completed"];
    for (size_t i = pending.size(); i > 0; --i) {
      JsonObject entry = pending[i - 1]; const std::string key = entry["key"].as<std::string>();
      if (accepted.count(key)) { done[key] = entry["endAt"]; pending.remove(i - 1); }
    }
    prune(document, now); return save(document);
  }
  bool observe(JsonObjectConst value, int64_t now) {
    if (!ready_ || !error_.empty() || now < 1704067200LL) return false;
    JsonDocument compact; JsonObject reading = compact.to<JsonObject>();
    if (!sample(value, now, reading) || compact.overflowed()) return false;
    const std::string source = reading["uri"].as<std::string>(); const int64_t at = reading["observedAt"];
    bool isOutside = false; for (const Plan &p : plans_) if (p.outdoor == source) isOutside = true;
    if (isOutside && temperature(reading)) {
      std::string encoded; serializeJson(reading, encoded); outside_.push_back({source, encoded, at});
      std::stable_sort(outside_.begin(), outside_.end(), [](const Outside &a, const Outside &b) { return a.at < b.at; });
      size_t count = 0; for (auto it = outside_.rbegin(); it != outside_.rend();) {
        if (it->uri == source && ++count > 2) it = std::vector<Outside>::reverse_iterator(outside_.erase(std::next(it).base())); else ++it;
      }
      while (outside_.size() > 64) outside_.erase(outside_.begin());
    }
    for (const Plan &plan : plans_) {
      if (plan.uri != source || pending_.count(plan.key) || completed_.count(plan.key) || reading["observedStartAt"].as<int64_t>() < plan.midnight || at < plan.start || at >= plan.end) continue;
      JsonDocument document; if (!load(document)) return false;
      prune(document, now); JsonArray pending = document["pending"];
      if (pending.size() >= MAX_PENDING) { warning_ = "daily_buffer_full"; return false; }
      JsonObject entry = pending.add<JsonObject>(); entry["key"] = plan.key; entry["binding"] = plan.binding; entry["endAt"] = plan.end;
      JsonArray values = entry["values"].to<JsonArray>(); values.add(reading);
      const Outside *context = nullptr;
      for (const Outside &outside : outside_) if (outside.uri == plan.outdoor && outside.at <= at && at - outside.at <= 300 && (!context || outside.at > context->at)) context = &outside;
      if (context) { JsonDocument parsed; if (!deserializeJson(parsed, context->value)) values.add(parsed.as<JsonObjectConst>()); }
      return save(document);
    }
    return true;
  }
  std::string replay(int64_t now) {
    if (!ready_ || !error_.empty() || !pendingCount_ || now < 1704067200LL) return "";
    JsonDocument document; if (!load(document)) return "";
    if (prune(document, now) && !save(document)) return "";
    JsonArrayConst pending = document["pending"];
    if (!pending.size() || pending[0]["values"][0]["observedAt"].as<int64_t>() > now + 30) return "";
    JsonDocument body; body["values"].set(pending[0]["values"]);
    std::string encoded; serializeJson(body, encoded); return encoded;
  }
};
