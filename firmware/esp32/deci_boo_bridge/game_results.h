#pragma once

#include <Arduino.h>

constexpr size_t MATCH_ID_SIZE = 33;
constexpr size_t PLAYER_NAME_SIZE = 57;

struct RoarMatch {
  char id[MATCH_ID_SIZE];
  char names[2][PLAYER_NAME_SIZE];
  uint16_t scores[2];
  bool ranked;
};

enum class SaveMatchResult { saved, duplicate, conflict, unavailable };

void loadGameResults();
SaveMatchResult saveGameResult(const RoarMatch &match);
bool hasGameResults();
String gameLeaderboard();
String recentGameResults();
