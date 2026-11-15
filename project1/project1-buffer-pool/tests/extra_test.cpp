// Extra tests written for the review: they cover the behaviours the three
// stock test files do NOT check (deadlock on FlushAllPages, dirty-flag reset,
// unnecessary bucket splits, resize stress, deeper LRU-K ordering).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>  // NOLINT

#include "buffer/buffer_pool_manager_instance.h"
#include "container/hash/extendible_hash_table.h"
#include "gtest/gtest.h"

namespace bustub {

// FlushAllPgsImp() must not deadlock on its own latch.
TEST(ExtraTest, FlushAllPagesDoesNotDeadlock) {
  auto *dm = new DiskManager("extra.db");
  auto *bpm = new BufferPoolManagerInstance(4, dm, 2);

  page_id_t pid;
  auto *p = bpm->NewPage(&pid);
  ASSERT_NE(nullptr, p);
  std::snprintf(p->GetData(), BUSTUB_PAGE_SIZE, "payload");
  ASSERT_TRUE(bpm->UnpinPage(pid, true));

  std::atomic<bool> done{false};
  std::thread t([bpm, &done]() {
    bpm->FlushAllPages();
    done.store(true);
  });

  for (int i = 0; i < 300 && !done.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const bool finished = done.load();
  EXPECT_TRUE(finished) << "FlushAllPages() did not return within 3s -> self-deadlock";
  if (!finished) {
    t.detach();
    return;  // leak on purpose: the pool is still locked by the stuck thread
  }
  t.join();

  // The page really did reach "disk".
  EXPECT_GT(dm->GetNumWrites(), 0);
  delete bpm;
  delete dm;
}

// FlushPageImp() must clear the dirty flag.
TEST(ExtraTest, FlushPageClearsDirtyFlag) {
  auto *dm = new DiskManager("extra.db");
  auto *bpm = new BufferPoolManagerInstance(2, dm, 2);

  page_id_t pid;
  auto *p = bpm->NewPage(&pid);
  ASSERT_NE(nullptr, p);
  std::snprintf(p->GetData(), BUSTUB_PAGE_SIZE, "hello");
  ASSERT_TRUE(bpm->UnpinPage(pid, true));
  EXPECT_TRUE(p->IsDirty());
  EXPECT_TRUE(bpm->FlushPage(pid));
  EXPECT_FALSE(p->IsDirty()) << "FlushPage() left the page dirty";

  delete bpm;
  delete dm;
}

// Dirty page must be written back on eviction and be recoverable afterwards.
TEST(ExtraTest, EvictionWritesBackDirtyPage) {
  auto *dm = new DiskManager("extra.db");
  auto *bpm = new BufferPoolManagerInstance(2, dm, 2);

  page_id_t p0 = INVALID_PAGE_ID;
  page_id_t p1 = INVALID_PAGE_ID;
  auto *a = bpm->NewPage(&p0);
  ASSERT_NE(nullptr, a);
  std::snprintf(a->GetData(), BUSTUB_PAGE_SIZE, "alpha");
  ASSERT_TRUE(bpm->UnpinPage(p0, true));
  ASSERT_NE(nullptr, bpm->NewPage(&p1));
  ASSERT_TRUE(bpm->UnpinPage(p1, false));

  // Force p0 out of the pool by filling it again.
  page_id_t p2 = INVALID_PAGE_ID;
  page_id_t p3 = INVALID_PAGE_ID;
  ASSERT_NE(nullptr, bpm->NewPage(&p2));
  ASSERT_NE(nullptr, bpm->NewPage(&p3));
  // Both frames are pinned by p2/p3; release them so a frame is available again.
  ASSERT_TRUE(bpm->UnpinPage(p2, false));
  ASSERT_TRUE(bpm->UnpinPage(p3, false));

  auto *back = bpm->FetchPage(p0);
  ASSERT_NE(nullptr, back);
  EXPECT_STREQ("alpha", back->GetData());

  delete bpm;
  delete dm;
}

// When every frame is pinned, NewPage/FetchPage must return nullptr.
TEST(ExtraTest, NullWhenPoolExhausted) {
  auto *dm = new DiskManager("extra.db");
  auto *bpm = new BufferPoolManagerInstance(3, dm, 2);

  page_id_t pid;
  for (int i = 0; i < 3; ++i) {
    ASSERT_NE(nullptr, bpm->NewPage(&pid));
  }
  EXPECT_EQ(nullptr, bpm->NewPage(&pid));
  EXPECT_EQ(nullptr, bpm->FetchPage(999));  // not in pool, no frame -> nullptr

  delete bpm;
  delete dm;
}

// DeletePage: pinned -> false, unknown -> true, after delete the frame is reusable.
TEST(ExtraTest, DeletePageSemantics) {
  auto *dm = new DiskManager("extra.db");
  auto *bpm = new BufferPoolManagerInstance(2, dm, 2);

  page_id_t pid;
  ASSERT_NE(nullptr, bpm->NewPage(&pid));
  EXPECT_FALSE(bpm->DeletePage(pid)) << "deleting a pinned page must fail";
  ASSERT_TRUE(bpm->UnpinPage(pid, false));
  EXPECT_TRUE(bpm->DeletePage(pid));
  EXPECT_TRUE(bpm->DeletePage(pid)) << "deleting twice should be a no-op returning true";
  // After deletion a frame is free again, so fetching re-materialises the (empty) page.
  auto *again = bpm->FetchPage(pid);
  ASSERT_NE(nullptr, again);
  EXPECT_EQ(pid, again->GetPageId());
  EXPECT_TRUE(bpm->UnpinPage(pid, false));

  delete bpm;
  delete dm;
}

// Updating an existing key must not split a full bucket.
TEST(ExtraTest, UpdateExistingKeyDoesNotSplit) {
  auto table = std::make_unique<ExtendibleHashTable<int, std::string>>(2);
  table->Insert(1, "a");
  table->Insert(2, "b");
  const int buckets_before = table->GetNumBuckets();

  table->Insert(2, "b2");  // bucket is full, but the key already exists
  EXPECT_EQ(buckets_before, table->GetNumBuckets()) << "update caused an unnecessary split";

  std::string v;
  EXPECT_TRUE(table->Find(2, v));
  EXPECT_EQ("b2", v);
}

// Many keys: insert / find / remove must stay consistent as the table grows.
TEST(ExtraTest, StressInsertFindRemove) {
  auto table = std::make_unique<ExtendibleHashTable<int, int>>(4);
  constexpr int kN = 3000;

  for (int i = 0; i < kN; ++i) {
    table->Insert(i, i * 3);
  }
  for (int i = 0; i < kN; ++i) {
    int v = -1;
    ASSERT_TRUE(table->Find(i, v)) << "missing key " << i;
    ASSERT_EQ(i * 3, v);
  }
  for (int i = 0; i < kN; i += 2) {
    ASSERT_TRUE(table->Remove(i)) << "remove failed for " << i;
  }
  for (int i = 0; i < kN; ++i) {
    int v = -1;
    const bool found = table->Find(i, v);
    ASSERT_EQ(i % 2 == 0, !found) << "key " << i << " wrong presence";
  }
  EXPECT_GT(table->GetGlobalDepth(), 0);
}

// k = 3: frames below k accesses are always evicted before frames at/above k.
TEST(ExtraTest, LRUKPrefersUnderK) {
  LRUKReplacer r(8, 3);

  r.RecordAccess(0);
  r.RecordAccess(0);
  r.RecordAccess(0);  // frame 0 now has 3 accesses -> protected list
  r.RecordAccess(1);
  r.RecordAccess(1);  // frame 1 has 2 accesses -> still "+inf"
  r.RecordAccess(2);  // frame 2 has 1 access -> "+inf"
  r.SetEvictable(0, true);
  r.SetEvictable(1, true);
  r.SetEvictable(2, true);
  ASSERT_EQ(3U, r.Size());

  frame_id_t victim = -1;
  ASSERT_TRUE(r.Evict(&victim));
  // Both 1 and 2 are still "+inf"; the tie is broken by earliest access time, and
  // frame 1 was accessed (ts 4/5) before frame 2 (ts 6).
  EXPECT_EQ(1, victim) << "older +inf frame should go first";
  ASSERT_TRUE(r.Evict(&victim));
  EXPECT_EQ(2, victim) << "second eviction must take the other +inf frame";
  ASSERT_TRUE(r.Evict(&victim));
  EXPECT_EQ(0, victim) << "only when all +inf frames are gone do we touch the k-distance list";
  EXPECT_FALSE(r.Evict(&victim));
}

// Remove() on an untracked frame must be a silent no-op; unknown ids are ignored
// by SetEvictable too, and Size() must never go negative/wrap.
TEST(ExtraTest, RemoveAndSizeEdgeCases) {
  LRUKReplacer r(4, 2);
  r.Remove(3);            // never seen -> no-op
  r.SetEvictable(3, true);  // never seen -> no-op
  EXPECT_EQ(0U, r.Size());

  r.RecordAccess(1);
  r.SetEvictable(1, false);  // already non-evictable -> no change
  EXPECT_EQ(0U, r.Size());
  r.SetEvictable(1, true);
  EXPECT_EQ(1U, r.Size());
  r.SetEvictable(1, true);  // toggling to the same value -> no double count
  EXPECT_EQ(1U, r.Size());
  r.Remove(1);
  EXPECT_EQ(0U, r.Size());
}

}  // namespace bustub