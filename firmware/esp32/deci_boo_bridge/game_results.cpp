#include "game_results.h"
#include <Preferences.h>
#include <memory>
#include <new>

namespace {
constexpr size_t MAX_RECENT = 24;
constexpr size_t MAX_LEADERS = 10;
constexpr char RESULTS_KEY[] = "results-v1";

struct Leader {
  char name[PLAYER_NAME_SIZE];
  uint16_t score;
};

struct GameResults {
  uint8_t matchCount;
  uint8_t leaderCount;
  RoarMatch matches[MAX_RECENT];
  Leader leaders[MAX_LEADERS];
};

GameResults results{};
Preferences storage;
bool storageReady = false;

void appendJsonString(String &json, const char *text) {
  json += '"';
  for (; *text; ++text) {
    if (*text == '"' || *text == '\\') json += '\\';
    json += *text;
  }
  json += '"';
}

void appendMatch(String &json, const RoarMatch &match) {
  json += "{\"id\":";
  appendJsonString(json, match.id);
  json += ",\"players\":[";
  appendJsonString(json, match.names[0]);
  json += ',';
  appendJsonString(json, match.names[1]);
  json += "],\"scores\":[";
  json += match.scores[0];
  json += ',';
  json += match.scores[1];
  json += "],\"winner\":";
  if (match.scores[0] == match.scores[1]) json += "null";
  else json += match.scores[0] > match.scores[1] ? '0' : '1';
  json += match.ranked ? ",\"ranked\":true}" : ",\"ranked\":false}";
}

void recordBest(GameResults &next, const char *name, uint16_t score) {
  size_t pos = 0;
  while (pos < next.leaderCount && strcmp(name, next.leaders[pos].name) != 0) ++pos;
  if (pos < next.leaderCount) {
    if (score <= next.leaders[pos].score) return;
  } else if (next.leaderCount < MAX_LEADERS) {
    ++next.leaderCount;
  } else {
    pos = MAX_LEADERS - 1;
    if (score <= next.leaders[pos].score) return;
  }

  while (pos > 0 && score > next.leaders[pos - 1].score) {
    next.leaders[pos] = next.leaders[pos - 1];
    --pos;
  }
  strcpy(next.leaders[pos].name, name);
  next.leaders[pos].score = score;
}
}

void loadGameResults() {
  storageReady = storage.begin("deci-boo", false);
  if (!storageReady || storage.getBytesLength(RESULTS_KEY) != sizeof(results)) return;
  if (storage.getBytes(RESULTS_KEY, &results, sizeof(results)) != sizeof(results) ||
      results.matchCount > MAX_RECENT || results.leaderCount > MAX_LEADERS) {
    results = {};
  }
}

SaveMatchResult saveGameResult(const RoarMatch &match) {
  for (size_t i = 0; i < results.matchCount; ++i) {
    const RoarMatch &saved = results.matches[i];
    if (strcmp(match.id, saved.id) != 0) continue;
    bool same = match.ranked == saved.ranked &&
                match.scores[0] == saved.scores[0] && match.scores[1] == saved.scores[1] &&
                strcmp(match.names[0], saved.names[0]) == 0 &&
                strcmp(match.names[1], saved.names[1]) == 0;
    return same ? SaveMatchResult::duplicate : SaveMatchResult::conflict;
  }
  if (!storageReady) return SaveMatchResult::unavailable;

  std::unique_ptr<GameResults> next(new (std::nothrow) GameResults(results));
  if (!next) return SaveMatchResult::unavailable;
  if (next->matchCount < MAX_RECENT) ++next->matchCount;
  memmove(next->matches + 1, next->matches, (next->matchCount - 1) * sizeof(RoarMatch));
  next->matches[0] = match;
  if (match.ranked) {
    recordBest(*next, match.names[0], match.scores[0]);
    recordBest(*next, match.names[1], match.scores[1]);
  }

  if (storage.putBytes(RESULTS_KEY, next.get(), sizeof(*next)) != sizeof(*next)) {
    return SaveMatchResult::unavailable;
  }
  results = *next;
  return SaveMatchResult::saved;
}

bool hasGameResults() {
  return results.matchCount > 0;
}

String gameLeaderboard() {
  String json = "{\"leaderboard\":[";
  json.reserve(1200);
  for (size_t i = 0; i < results.leaderCount; ++i) {
    if (i) json += ',';
    json += "{\"name\":";
    appendJsonString(json, results.leaders[i].name);
    json += ",\"score\":";
    json += results.leaders[i].score;
    json += '}';
  }
  json += "],\"leaderboard_text\":";
  String summary;
  for (size_t i = 0; i < results.leaderCount; ++i) {
    if (i) summary += "  |  ";
    summary += static_cast<unsigned>(i + 1);
    summary += ". ";
    summary += results.leaders[i].name;
    summary += " · ";
    summary += results.leaders[i].score;
  }
  appendJsonString(json, summary.isEmpty() ? "ยังไม่มีคะแนนจัดอันดับ" : summary.c_str());
  json += ",\"last_match\":";
  if (hasGameResults()) appendMatch(json, results.matches[0]);
  else json += "null";
  json += '}';
  return json;
}

String recentGameResults() {
  String json = "{\"matches\":[";
  for (size_t i = 0; i < results.matchCount; ++i) {
    if (i) json += ',';
    appendMatch(json, results.matches[i]);
  }
  json += "]}";
  return json;
}
