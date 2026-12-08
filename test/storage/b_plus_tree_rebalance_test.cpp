#include <algorithm>
#include <numeric>
#include <random>
#include <set>
#include <thread>  // NOLINT
#include <vector>

#include "buffer/buffer_pool_manager_instance.h"
#include "gtest/gtest.h"
#include "storage/disk/disk_manager_memory.h"
#include "storage/index/b_plus_tree.h"
#include "test_util.h"  // NOLINT

namespace bustub {
namespace {
using TestTree = BPlusTree<GenericKey<8>, RID, GenericComparator<8>>;

auto MakeKey(int64_t value) -> GenericKey<8> {
  GenericKey<8> key;
  key.SetFromInteger(value);
  return key;
}

void CheckScan(TestTree *tree, const std::set<int> &expected) {
  auto position = expected.begin();
  for (const auto &item : *tree) {
    ASSERT_NE(position, expected.end());
    EXPECT_EQ(item.first.ToString(), *position);
    EXPECT_EQ(item.second.GetSlotNum(), static_cast<uint32_t>(*position));
    ++position;
  }
  EXPECT_EQ(position, expected.end());
}

// Small odd/even capacities force recursive splits, borrowing in both
// directions, merges and root contraction. Reopening also exercises page zero.
TEST(BPlusTreeRebalanceTest, SmallPagesAndReopen) {
  auto schema = ParseCreateStatement("a bigint");
  GenericComparator<8> comparator(schema.get());
  for (auto capacities : {std::pair{2, 2}, std::pair{3, 3}, std::pair{4, 5}, std::pair{5, 4}}) {
    SCOPED_TRACE(::testing::Message() << capacities.first << "/" << capacities.second);
    DiskManagerUnlimitedMemory disk;
    BufferPoolManagerInstance bpm(80, &disk);
    page_id_t header;
    ASSERT_NE(bpm.NewPage(&header), nullptr);
    ASSERT_EQ(header, HEADER_PAGE_ID);
    bpm.UnpinPage(header, true);
    std::set<int> expected;
    std::vector<int> keys(120);
    std::iota(keys.begin(), keys.end(), 1);
    std::mt19937 rng(15445);
    std::shuffle(keys.begin(), keys.end(), rng);

    {
      TestTree tree("small", &bpm, comparator, capacities.first, capacities.second);
      for (int n : keys) {
        auto key = MakeKey(2 * n);
        ASSERT_TRUE(tree.Insert(key, RID(0, 2 * n)));
        EXPECT_FALSE(tree.Insert(key, RID(1, 0)));
        expected.insert(2 * n);
      }
      CheckScan(&tree, expected);
      for (int n : keys) {
        if (n % 3 != 0) {
          tree.Remove(MakeKey(2 * n));
          tree.Remove(MakeKey(2 * n));
          expected.erase(2 * n);
        }
      }
      CheckScan(&tree, expected);
    }
    TestTree reopened("small", &bpm, comparator, capacities.first, capacities.second);
    CheckScan(&reopened, expected);
    for (int n = 0; n <= 242; ++n) {
      auto expect = expected.lower_bound(n);
      auto it = reopened.Begin(MakeKey(n));
      ASSERT_EQ(it.IsEnd(), expect == expected.end());
      if (!it.IsEnd()) {
        auto copy = it;
        ++it;
        EXPECT_EQ((*copy).first.ToString(), *expect);
      }
    }
    for (int n : expected) {
      reopened.Remove(MakeKey(n));
    }
    EXPECT_TRUE(reopened.IsEmpty());
    EXPECT_EQ(reopened.Begin(), reopened.End());
    ASSERT_TRUE(reopened.Insert(MakeKey(77), RID(0, 77)));
    CheckScan(&reopened, {77});
  }
}

TEST(BPlusTreeRebalanceTest, ColdBufferPoolReadsSavedRoots) {
  auto schema = ParseCreateStatement("a bigint");
  GenericComparator<8> comparator(schema.get());
  DiskManagerUnlimitedMemory disk;
  std::set<int> expected;
  {
    BufferPoolManagerInstance bpm(24, &disk);
    page_id_t header;
    ASSERT_NE(bpm.NewPage(&header), nullptr);
    bpm.UnpinPage(header, true);
    TestTree growing("growing", &bpm, comparator, 3, 4);
    TestTree emptied("emptied", &bpm, comparator, 3, 4);
    for (int n = 0; n < 80; ++n) {
      ASSERT_TRUE(growing.Insert(MakeKey(n), RID(0, n)));
      ASSERT_TRUE(emptied.Insert(MakeKey(n), RID(0, n)));
      expected.insert(n);
    }
    for (int n : expected) {
      emptied.Remove(MakeKey(n));
    }
    bpm.FlushAllPages();
  }
  BufferPoolManagerInstance cold(12, &disk);
  TestTree growing("growing", &cold, comparator, 3, 4);
  TestTree emptied("emptied", &cold, comparator, 3, 4);
  CheckScan(&growing, expected);
  EXPECT_TRUE(emptied.IsEmpty());
}

TEST(BPlusTreeRebalanceTest, ScanWhileRemovingAlternatingKeys) {
  auto schema = ParseCreateStatement("a bigint");
  GenericComparator<8> comparator(schema.get());
  DiskManagerUnlimitedMemory disk;
  BufferPoolManagerInstance bpm(40, &disk);
  page_id_t header;
  ASSERT_NE(bpm.NewPage(&header), nullptr);
  bpm.UnpinPage(header, true);
  TestTree tree("concurrent", &bpm, comparator, 4, 4);
  for (int n = 0; n < 800; ++n) {
    ASSERT_TRUE(tree.Insert(MakeKey(n), RID(0, n)));
  }
  std::thread writer([&tree] {
    for (int n = 799; n > 0; n -= 2) {
      tree.Remove(MakeKey(n));
    }
  });
  for (int round = 0; round < 5; ++round) {
    int next_even = 0;
    int64_t previous = -1;
    for (const auto &item : tree) {
      auto key = item.first.ToString();
      EXPECT_GT(key, previous);
      previous = key;
      if (key % 2 == 0) {
        EXPECT_EQ(key, next_even);
        next_even += 2;
      }
    }
    EXPECT_EQ(next_even, 800);
  }
  writer.join();
}
}  // namespace
}  // namespace bustub
