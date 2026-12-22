// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/metal/schedule.h"

#include <deque>
#include <string>
#include <vector>

#include "iree/base/api.h"
#include "iree/testing/gtest.h"
#include "iree/testing/status_matchers.h"

namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

struct Command {
  iree_hal_metal_schedule_entry_t entry;
  char name;
};

class ScheduleTest : public ::testing::Test {
 protected:
  void SetUp() override {
    iree_hal_metal_schedule_initialize(iree_allocator_system(), &schedule_);
  }
  void TearDown() override { iree_hal_metal_schedule_deinitialize(&schedule_); }

  // Schedules |text|, whose letters are commands and '|' barriers. Returns the
  // level after it.
  iree_host_size_t Append(iree_host_size_t start_level, const char* text) {
    iree_hal_metal_schedule_entry_t* head = nullptr;
    iree_hal_metal_schedule_entry_t** link = &head;
    bool needs_barrier = false;
    for (; *text; ++text) {
      if (*text == '|') {
        needs_barrier = true;
        continue;
      }
      commands_.push_back(Command{{nullptr, needs_barrier}, *text});
      needs_barrier = false;
      *link = &commands_.back().entry;
      link = &commands_.back().entry.next;
    }
    iree_host_size_t next_level = 0;
    IREE_EXPECT_OK(iree_hal_metal_schedule_append(&schedule_, start_level, head,
                                                  &next_level));
    return next_level;
  }

  // Returns the names of the commands of each level.
  std::vector<std::string> Levels() {
    std::vector<std::string> levels;
    for (iree_host_size_t i = 0; i < schedule_.level_count; ++i) {
      std::string names;
      for (auto* entry = schedule_.levels[i].head; entry; entry = entry->next) {
        names += reinterpret_cast<Command*>(entry)->name;
      }
      levels.push_back(names);
    }
    return levels;
  }

  iree_hal_metal_schedule_t schedule_;
  std::deque<Command> commands_;
};

TEST_F(ScheduleTest, IndependentCommandsShareLevel) {
  EXPECT_EQ(Append(0, "a"), 1u);
  EXPECT_EQ(Append(0, "b"), 1u);
  EXPECT_EQ(Append(0, "cd"), 1u);
  EXPECT_THAT(Levels(), ElementsAre("abcd"));
  EXPECT_EQ(schedule_.entry_count, 4u);
}

TEST_F(ScheduleTest, IndependentSequencesInterleave) {
  EXPECT_EQ(Append(0, "a|b|c"), 3u);
  EXPECT_EQ(Append(0, "d|e"), 2u);
  EXPECT_EQ(Append(0, "f|gh|i|j"), 4u);
  EXPECT_THAT(Levels(), ElementsAre("adf", "begh", "ci", "j"));
}

TEST_F(ScheduleTest, DependentSequencesFollow) {
  const iree_host_size_t a = Append(0, "a|b");
  const iree_host_size_t c = Append(0, "c");
  // A fork after one sequence and a join of both.
  EXPECT_EQ(Append(c, "d"), 2u);
  EXPECT_EQ(Append(c, "e|f"), 3u);
  EXPECT_EQ(Append(iree_max(a, c), "g"), 3u);
  EXPECT_THAT(Levels(), ElementsAre("ac", "bde", "fg"));
}

TEST_F(ScheduleTest, LeadingBarrierAddsNoLevel) {
  EXPECT_EQ(Append(0, "|a|b"), 2u);
  EXPECT_EQ(Append(2, "|c"), 3u);
  EXPECT_THAT(Levels(), ElementsAre("a", "b", "c"));
}

TEST_F(ScheduleTest, EmptySequencePassesLevelOn) {
  EXPECT_EQ(Append(0, ""), 0u);
  EXPECT_THAT(Levels(), IsEmpty());
  const iree_host_size_t level = Append(0, "a|b");
  EXPECT_EQ(Append(level, ""), level);
  EXPECT_EQ(Append(level, "c"), 3u);
  EXPECT_THAT(Levels(), ElementsAre("a", "b", "c"));
}

TEST_F(ScheduleTest, ResetRemovesEverything) {
  Append(0, "a|b|c");
  iree_hal_metal_schedule_reset(&schedule_);
  EXPECT_EQ(schedule_.entry_count, 0u);
  EXPECT_EQ(Append(0, "d|e"), 2u);
  EXPECT_THAT(Levels(), ElementsAre("d", "e"));
}

TEST_F(ScheduleTest, GrowsBeyondInitialCapacity) {
  iree_host_size_t level = 0;
  for (int i = 0; i < 100; ++i) {
    level = Append(level, "a");
    Append(0, "b");
  }
  EXPECT_EQ(level, 100u);
  const std::vector<std::string> levels = Levels();
  ASSERT_EQ(levels.size(), 100u);
  EXPECT_EQ(levels[0], "a" + std::string(100, 'b'));
  EXPECT_EQ(levels[99], "a");
}

}  // namespace
