#include <algorithm>
#include <deque>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/exception.h"
#include "common/logger.h"
#include "common/rid.h"
#include "storage/index/b_plus_tree.h"
#include "storage/page/header_page.h"

namespace bustub {
namespace {

auto CheckFrame(Page *page) -> Page * {
  if (page == nullptr) {
    throw Exception(ExceptionType::OUT_OF_MEMORY, "No frame available for a B+ tree operation");
  }
  return page;
}

void DropWrite(BufferPoolManager *bpm, Page *page, bool dirty) {
  auto id = page->GetPageId();
  page->WUnlatch();
  bpm->UnpinPage(id, dirty);
}

struct WritePageDeleter {
  BufferPoolManager *bpm_;
  void operator()(Page *page) const { DropWrite(bpm_, page, true); }
};
using WritePage = std::unique_ptr<Page, WritePageDeleter>;

auto LockWrite(BufferPoolManager *bpm, Page *page) -> WritePage {
  CheckFrame(page)->WLatch();
  return WritePage(page, {bpm});
}

auto NewNode(BufferPoolManager *bpm) -> WritePage {
  page_id_t id;
  return LockWrite(bpm, bpm->NewPage(&id));
}

template <typename Node>
auto As(Page *page) -> Node * {
  return reinterpret_cast<Node *>(page->GetData());
}

template <typename Node, typename Entry>
void InsertAt(Node *node, int index, const Entry &entry) {
  for (int i = node->GetSize(); i > index; --i) {
    node->EntryAt(i) = node->EntryAt(i - 1);
  }
  node->EntryAt(index) = entry;
  node->IncreaseSize(1);
}

template <typename Node>
void EraseAt(Node *node, int index) {
  for (int i = index + 1; i < node->GetSize(); ++i) {
    node->EntryAt(i - 1) = node->EntryAt(i);
  }
  node->IncreaseSize(-1);
}

template <typename Node>
void MoveSuffix(Node *from, int first, Node *to) {
  for (int i = first; i < from->GetSize(); ++i) {
    to->EntryAt(to->GetSize()) = from->EntryAt(i);
    to->IncreaseSize(1);
  }
  from->SetSize(first);
}

auto CanAbsorb(BPlusTreePage *node, bool insert) -> bool {
  if (insert) {
    int limit = node->GetMaxSize() - (node->IsLeafPage() ? 1 : 0);
    return node->GetSize() < limit;
  }
  return node->GetSize() > node->GetMinSize();
}

}  // namespace

// Contains only the write-latched suffix of the search path. A safe child
// cannot propagate a split/merge upward, so the ancestors can be released.
class BPlusTreeWritePath {
 public:
  BPlusTreeWritePath(BufferPoolManager *bpm, std::shared_mutex &root, Transaction *txn)
      : bpm_(bpm),
        root_lock_(root),
        pages_(txn == nullptr ? local_pages_ : *txn->GetPageSet()),
        retired_(txn == nullptr ? local_retired_ : *txn->GetDeletedPageSet()) {}
  ~BPlusTreeWritePath() { Clear(); }

  void Clear() {
    for (auto *page : repair_pins_) {
      bpm_->UnpinPage(page->GetPageId(), false);
    }
    repair_pins_.clear();
    while (!pages_.empty()) {
      Pop();
    }
    for (auto id : retired_) {
      bpm_->DeletePage(id);
    }
    retired_.clear();
    if (root_lock_.owns_lock()) {
      root_lock_.unlock();
    }
  }

  void Push(Page *page) {
    auto guard = LockWrite(bpm_, page);
    pages_.push_back(guard.get());
    guard.release();
  }

  void PinForRepair(page_id_t id) {
    auto *page = CheckFrame(bpm_->FetchPage(id));
    repair_pins_.push_back(page);
  }

  void ReleaseAncestors() {
    auto *child = pages_.back();
    pages_.pop_back();
    Clear();
    pages_.push_back(child);
  }

  void Pop() {
    auto *page = pages_.back();
    pages_.pop_back();
    DropWrite(bpm_, page, dirty_);
  }

  auto Back() -> Page * { return pages_.back(); }
  auto Pages() const -> const std::deque<Page *> & { return pages_; }
  void Retire(page_id_t id) { retired_.insert(id); }
  void MarkDirty() { dirty_ = true; }
  void Restart() {
    Clear();
    dirty_ = false;
    root_lock_.lock();
  }

 private:
  BufferPoolManager *bpm_;
  std::unique_lock<std::shared_mutex> root_lock_;
  std::vector<Page *> repair_pins_;
  std::deque<Page *> local_pages_;
  std::unordered_set<page_id_t> local_retired_;
  std::deque<Page *> &pages_;
  std::unordered_set<page_id_t> &retired_;
  bool dirty_{false};
};

INDEX_TEMPLATE_ARGUMENTS
BPLUSTREE_TYPE::BPlusTree(std::string name, BufferPoolManager *buffer_pool_manager, const KeyComparator &comparator,
                          int leaf_max_size, int internal_max_size)
    : index_name_(std::move(name)),
      root_page_id_(INVALID_PAGE_ID),
      buffer_pool_manager_(buffer_pool_manager),
      comparator_(comparator),
      leaf_max_size_(leaf_max_size),
      internal_max_size_(internal_max_size) {
  if (leaf_max_size < 2 || static_cast<size_t>(leaf_max_size) > LeafPage::CAPACITY || internal_max_size < 2 ||
      static_cast<size_t>(internal_max_size) > InternalPage::CAPACITY) {
    throw std::invalid_argument("Invalid B+ tree page capacity");
  }
  if (index_name_.size() >= 32) {
    throw std::invalid_argument("Index name does not fit in the header page");
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::LoadRoot() const {
  // The caller can allocate the database header after constructing the tree.
  std::call_once(load_root_, [this] {
    auto page = INDEXITERATOR_TYPE::Read(buffer_pool_manager_, HEADER_PAGE_ID);
    static_cast<HeaderPage *>(page.get())->GetRootId(index_name_, &root_page_id_);
  });
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::UpdateRootPageId(page_id_t id) {
  auto header = LockWrite(buffer_pool_manager_, buffer_pool_manager_->FetchPage(HEADER_PAGE_ID));
  auto *records = static_cast<HeaderPage *>(header.get());
  if (!records->UpdateRecord(index_name_, id)) {
    if (records->GetRecordCount() >= (BUSTUB_PAGE_SIZE - 4) / 36) {
      throw std::length_error("B+ tree header page is full");
    }
    records->InsertRecord(index_name_, id);
  }
  root_page_id_ = id;
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmpty() const -> bool {
  LoadRoot();
  std::shared_lock lock(root_latch_);
  return root_page_id_ == INVALID_PAGE_ID;
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetRootPageId() -> page_id_t {
  LoadRoot();
  std::shared_lock lock(root_latch_);
  return root_page_id_;
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FindLeaf(const KeyType *key) -> ReadPage {
  LoadRoot();
  std::shared_lock lock(root_latch_);
  if (root_page_id_ == INVALID_PAGE_ID) {
    return nullptr;
  }
  auto page = INDEXITERATOR_TYPE::Read(buffer_pool_manager_, root_page_id_);
  lock.unlock();
  while (!As<BPlusTreePage>(page.get())->IsLeafPage()) {
    auto *inner = As<InternalPage>(page.get());
    int slot = key == nullptr ? 0 : inner->ChildIndex(*key, comparator_);
    page = INDEXITERATOR_TYPE::Read(buffer_pool_manager_, inner->ValueAt(slot));
  }
  return page;
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValue(const KeyType &key, std::vector<ValueType> *result, Transaction *transaction) -> bool {
  auto page = FindLeaf(&key);
  if (page == nullptr) {
    return false;
  }
  auto *leaf = As<LeafPage>(page.get());
  int slot = leaf->LowerBound(key, comparator_);
  if (slot == leaf->GetSize() || comparator_(leaf->KeyAt(slot), key) != 0) {
    return false;
  }
  result->push_back(leaf->EntryAt(slot).second);
  return true;
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::FindWritePath(const KeyType &key, bool insert, BPlusTreeWritePath *path) {
  auto id = root_page_id_;
  while (id != INVALID_PAGE_ID) {
    path->Push(buffer_pool_manager_->FetchPage(id));
    auto *node = As<BPlusTreePage>(path->Back());
    if (CanAbsorb(node, insert)) {
      path->ReleaseAncestors();
    }
    if (node->IsLeafPage()) {
      return;
    }
    // A fanout of two admits singleton internal pages. Give the child a
    // sibling before descending, so an empty leaf can always be unlinked.
    if (!insert && node->GetSize() == 1) {
      PrepareRepair(path);
      path->MarkDirty();
      RepairUnderflow(path, true);
      path->Restart();
      id = root_page_id_;
      continue;
    }
    auto *inner = static_cast<InternalPage *>(node);
    id = inner->ValueAt(inner->ChildIndex(key, comparator_));
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Reparent(page_id_t child, page_id_t parent) {
  auto page = LockWrite(buffer_pool_manager_, buffer_pool_manager_->FetchPage(child));
  As<BPlusTreePage>(page.get())->SetParentPageId(parent);
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Insert(const KeyType &key, const ValueType &value, Transaction *transaction) -> bool {
  LoadRoot();
  BPlusTreeWritePath path(buffer_pool_manager_, root_latch_, transaction);
  FindWritePath(key, true, &path);
  if (path.Pages().empty()) {
    auto root = NewNode(buffer_pool_manager_);
    auto *leaf = As<LeafPage>(root.get());
    leaf->Init(root->GetPageId(), INVALID_PAGE_ID, leaf_max_size_);
    InsertAt(leaf, 0, std::make_pair(key, value));
    UpdateRootPageId(leaf->GetPageId());
    return true;
  }
  auto *leaf = As<LeafPage>(path.Back());
  int slot = leaf->LowerBound(key, comparator_);
  if (slot < leaf->GetSize() && comparator_(leaf->KeyAt(slot), key) == 0) {
    return false;
  }
  path.MarkDirty();
  if (CanAbsorb(leaf, true)) {
    InsertAt(leaf, slot, std::make_pair(key, value));
  } else {
    SplitAndInsert(leaf, slot, key, value, &path);
  }
  return true;
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::SplitAndInsert(LeafPage *leaf, int slot, const KeyType &key, const ValueType &value,
                                    BPlusTreeWritePath *path) {
  // Reserve the split pages before changing the leaf. An exhausted buffer pool
  // can then reject the insert without leaving a half-split search path.
  std::vector<page_id_t> spare;
  spare.reserve(path->Pages().size() + 1);
  try {
    for (auto it = path->Pages().rbegin(); it != path->Pages().rend(); ++it) {
      auto *node = As<BPlusTreePage>(*it);
      if (CanAbsorb(node, true)) {
        break;
      }
      spare.push_back(NewNode(buffer_pool_manager_)->GetPageId());
      if (node->IsRootPage()) {
        spare.push_back(NewNode(buffer_pool_manager_)->GetPageId());
      }
    }
  } catch (...) {
    for (auto id : spare) {
      buffer_pool_manager_->DeletePage(id);
    }
    throw;
  }
  // An unpublished page needs no pin between allocation and initialization.
  // This keeps a cascading split from pinning two complete root-to-leaf paths.
  auto take_spare = [&]() {
    auto page = LockWrite(buffer_pool_manager_, buffer_pool_manager_->FetchPage(spare.back()));
    spare.pop_back();
    return page;
  };
  auto right = take_spare();
  auto *new_leaf = As<LeafPage>(right.get());
  new_leaf->Init(right->GetPageId(), leaf->GetParentPageId(), leaf_max_size_);
  InsertAt(leaf, slot, std::make_pair(key, value));
  MoveSuffix(leaf, leaf->GetSize() / 2, new_leaf);
  new_leaf->SetNextPageId(leaf->GetNextPageId());
  leaf->SetNextPageId(new_leaf->GetPageId());

  auto separator = new_leaf->KeyAt(0);
  auto left_id = leaf->GetPageId();
  auto right_id = new_leaf->GetPageId();
  right.reset();
  path->Pop();

  while (!path->Pages().empty()) {
    auto *parent = As<InternalPage>(path->Back());
    int pos = parent->ValueIndex(left_id) + 1;
    auto entry = std::make_pair(separator, right_id);
    if (parent->GetSize() < parent->GetMaxSize()) {
      InsertAt(parent, pos, entry);
      return;
    }

    auto sibling = take_spare();
    auto *new_inner = As<InternalPage>(sibling.get());
    new_inner->Init(sibling->GetPageId(), parent->GetParentPageId(), internal_max_size_);
    // Split the conceptual (capacity + 1) children without writing past the page.
    int left_count = (parent->GetSize() + 1) / 2;
    if (pos < left_count) {
      MoveSuffix(parent, left_count - 1, new_inner);
      InsertAt(parent, pos, entry);
    } else {
      MoveSuffix(parent, left_count, new_inner);
      InsertAt(new_inner, pos - left_count, entry);
    }
    for (int i = 0; i < new_inner->GetSize(); ++i) {
      Reparent(new_inner->ValueAt(i), new_inner->GetPageId());
    }
    separator = new_inner->KeyAt(0);
    left_id = parent->GetPageId();
    right_id = new_inner->GetPageId();
    path->Pop();
  }

  auto root = take_spare();
  auto *inner = As<InternalPage>(root.get());
  inner->Init(root->GetPageId(), INVALID_PAGE_ID, internal_max_size_);
  InsertAt(inner, 0, std::make_pair(KeyType{}, left_id));
  InsertAt(inner, 1, std::make_pair(separator, right_id));
  Reparent(left_id, root->GetPageId());
  Reparent(right_id, root->GetPageId());
  UpdateRootPageId(root->GetPageId());
}

// Reserve sibling frames while all routing ancestors are stable. In particular,
// a failed fetch must happen before the leaf loses its key.
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::PrepareRepair(BPlusTreeWritePath *path) {
  const auto &pages = path->Pages();
  for (size_t depth = pages.size(); depth > 0; --depth) {
    auto *node = As<BPlusTreePage>(pages[depth - 1]);
    if (node->GetSize() > node->GetMinSize()) {
      break;
    }
    if (node->IsRootPage()) {
      path->PinForRepair(HEADER_PAGE_ID);
      break;
    }
    auto *parent = As<InternalPage>(pages[depth - 2]);
    int slot = parent->ValueIndex(node->GetPageId());
    path->PinForRepair(parent->ValueAt(slot == 0 ? 1 : slot - 1));
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Remove(const KeyType &key, Transaction *transaction) {
  LoadRoot();
  BPlusTreeWritePath path(buffer_pool_manager_, root_latch_, transaction);
  FindWritePath(key, false, &path);
  if (path.Pages().empty()) {
    return;
  }
  auto *leaf = As<LeafPage>(path.Back());
  int slot = leaf->LowerBound(key, comparator_);
  if (slot == leaf->GetSize() || comparator_(leaf->KeyAt(slot), key) != 0) {
    return;
  }
  PrepareRepair(&path);
  path.MarkDirty();
  EraseAt(leaf, slot);
  RepairUnderflow(&path);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RepairUnderflow(BPlusTreeWritePath *path, bool force) {
  while (!path->Pages().empty()) {
    auto *page = path->Back();
    auto *node = As<BPlusTreePage>(page);
    if (!force && node->GetSize() >= node->GetMinSize()) {
      return;
    }
    force = false;
    if (node->IsRootPage()) {
      page_id_t new_root = INVALID_PAGE_ID;
      if (!node->IsLeafPage()) {
        new_root = static_cast<InternalPage *>(node)->ValueAt(0);
        Reparent(new_root, INVALID_PAGE_ID);
      }
      UpdateRootPageId(new_root);
      path->Retire(node->GetPageId());
      return;
    }

    auto *parent = As<InternalPage>(path->Pages()[path->Pages().size() - 2]);
    int index = parent->ValueIndex(node->GetPageId());
    bool use_left = index > 0;
    int right_slot = use_left ? index : index + 1;
    auto sibling_id = parent->ValueAt(use_left ? index - 1 : index + 1);
    auto *sibling_page = CheckFrame(buffer_pool_manager_->FetchPage(sibling_id));
    if (use_left) {
      // The parent excludes new tree traversals. Reorder the sibling latches
      // so a forward scan cannot wait on a right page while we wait on its left.
      page->WUnlatch();
    }
    auto sibling_guard = LockWrite(buffer_pool_manager_, sibling_page);
    if (use_left) {
      page->WLatch();
    }
    auto *sibling = As<BPlusTreePage>(sibling_page);
    auto *left = use_left ? sibling : node;
    auto *right = use_left ? node : sibling;
    if (sibling->GetSize() > sibling->GetMinSize()) {
      if (node->IsLeafPage()) {
        auto *from = static_cast<LeafPage *>(sibling);
        auto *to = static_cast<LeafPage *>(node);
        int source = use_left ? from->GetSize() - 1 : 0;
        InsertAt(to, use_left ? 0 : to->GetSize(), from->EntryAt(source));
        EraseAt(from, source);
        parent->SetKeyAt(right_slot, static_cast<LeafPage *>(right)->KeyAt(0));
      } else {
        auto *from = static_cast<InternalPage *>(sibling);
        auto *to = static_cast<InternalPage *>(node);
        int source = use_left ? from->GetSize() - 1 : 0;
        auto moved = from->EntryAt(source);
        auto fence = parent->KeyAt(right_slot);
        if (use_left) {
          to->SetKeyAt(0, fence);
          parent->SetKeyAt(right_slot, moved.first);
          InsertAt(to, 0, moved);
        } else {
          parent->SetKeyAt(right_slot, from->KeyAt(1));
          InsertAt(to, to->GetSize(), std::make_pair(fence, moved.second));
        }
        EraseAt(from, source);
        Reparent(moved.second, to->GetPageId());
      }
      return;
    }

    if (node->IsLeafPage()) {
      auto *dst = static_cast<LeafPage *>(left);
      auto *src = static_cast<LeafPage *>(right);
      MoveSuffix(src, 0, dst);
      dst->SetNextPageId(src->GetNextPageId());
    } else {
      auto *dst = static_cast<InternalPage *>(left);
      auto *src = static_cast<InternalPage *>(right);
      src->SetKeyAt(0, parent->KeyAt(right_slot));
      for (int i = 0; i < src->GetSize(); ++i) {
        Reparent(src->ValueAt(i), dst->GetPageId());
      }
      MoveSuffix(src, 0, dst);
    }
    EraseAt(parent, right_slot);
    path->Retire(right->GetPageId());
    path->Pop();
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin() -> INDEXITERATOR_TYPE {
  return INDEXITERATOR_TYPE(buffer_pool_manager_, FindLeaf(nullptr), 0);
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin(const KeyType &key) -> INDEXITERATOR_TYPE {
  auto page = FindLeaf(&key);
  int slot = page == nullptr ? 0 : As<LeafPage>(page.get())->LowerBound(key, comparator_);
  return INDEXITERATOR_TYPE(buffer_pool_manager_, std::move(page), slot);
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::End() -> INDEXITERATOR_TYPE { return {}; }

/*
 * This method is used for test only
 * Read data from file and insert one by one
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::InsertFromFile(const std::string &file_name, Transaction *transaction) {
  int64_t key;
  std::ifstream input(file_name);
  while (input >> key) {
    KeyType index_key;
    index_key.SetFromInteger(key);
    RID rid(key);
    Insert(index_key, rid, transaction);
  }
}
/*
 * This method is used for test only
 * Read data from file and remove one by one
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RemoveFromFile(const std::string &file_name, Transaction *transaction) {
  int64_t key;
  std::ifstream input(file_name);
  while (input >> key) {
    KeyType index_key;
    index_key.SetFromInteger(key);
    Remove(index_key, transaction);
  }
}

/**
 * This method is used for debug only, You don't need to modify
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Draw(BufferPoolManager *bpm, const std::string &outf) {
  if (IsEmpty()) {
    LOG_WARN("Draw an empty tree");
    return;
  }
  std::ofstream out(outf);
  out << "digraph G {" << std::endl;
  ToGraph(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_page_id_)->GetData()), bpm, out);
  out << "}" << std::endl;
  out.flush();
  out.close();
}

/**
 * This method is used for debug only, You don't need to modify
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Print(BufferPoolManager *bpm) {
  if (IsEmpty()) {
    LOG_WARN("Print an empty tree");
    return;
  }
  ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_page_id_)->GetData()), bpm);
}

/**
 * This method is used for debug only, You don't need to modify
 * @tparam KeyType
 * @tparam ValueType
 * @tparam KeyComparator
 * @param page
 * @param bpm
 * @param out
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToGraph(BPlusTreePage *page, BufferPoolManager *bpm, std::ofstream &out) const {
  std::string leaf_prefix("LEAF_");
  std::string internal_prefix("INT_");
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    // Print node name
    out << leaf_prefix << leaf->GetPageId();
    // Print node properties
    out << "[shape=plain color=green ";
    // Print data of the node
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    // Print data
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">P=" << leaf->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">"
        << "max_size=" << leaf->GetMaxSize() << ",min_size=" << leaf->GetMinSize() << ",size=" << leaf->GetSize()
        << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < leaf->GetSize(); i++) {
      out << "<TD>" << leaf->KeyAt(i) << "</TD>\n";
    }
    out << "</TR>";
    // Print table end
    out << "</TABLE>>];\n";
    // Print Leaf node link if there is a next page
    if (leaf->GetNextPageId() != INVALID_PAGE_ID) {
      out << leaf_prefix << leaf->GetPageId() << " -> " << leaf_prefix << leaf->GetNextPageId() << ";\n";
      out << "{rank=same " << leaf_prefix << leaf->GetPageId() << " " << leaf_prefix << leaf->GetNextPageId() << "};\n";
    }

    // Print parent links if there is a parent
    if (leaf->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << leaf->GetParentPageId() << ":p" << leaf->GetPageId() << " -> " << leaf_prefix
          << leaf->GetPageId() << ";\n";
    }
  } else {
    auto *inner = reinterpret_cast<InternalPage *>(page);
    // Print node name
    out << internal_prefix << inner->GetPageId();
    // Print node properties
    out << "[shape=plain color=pink ";  // why not?
    // Print data of the node
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    // Print data
    out << "<TR><TD COLSPAN=\"" << inner->GetSize() << "\">P=" << inner->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << inner->GetSize() << "\">"
        << "max_size=" << inner->GetMaxSize() << ",min_size=" << inner->GetMinSize() << ",size=" << inner->GetSize()
        << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < inner->GetSize(); i++) {
      out << "<TD PORT=\"p" << inner->ValueAt(i) << "\">";
      if (i > 0) {
        out << inner->KeyAt(i);
      } else {
        out << " ";
      }
      out << "</TD>\n";
    }
    out << "</TR>";
    // Print table end
    out << "</TABLE>>];\n";
    // Print Parent link
    if (inner->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << inner->GetParentPageId() << ":p" << inner->GetPageId() << " -> " << internal_prefix
          << inner->GetPageId() << ";\n";
    }
    // Print leaves
    for (int i = 0; i < inner->GetSize(); i++) {
      auto child_page = reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(inner->ValueAt(i))->GetData());
      ToGraph(child_page, bpm, out);
      if (i > 0) {
        auto sibling_page = reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(inner->ValueAt(i - 1))->GetData());
        if (!sibling_page->IsLeafPage() && !child_page->IsLeafPage()) {
          out << "{rank=same " << internal_prefix << sibling_page->GetPageId() << " " << internal_prefix
              << child_page->GetPageId() << "};\n";
        }
        bpm->UnpinPage(sibling_page->GetPageId(), false);
      }
    }
  }
  bpm->UnpinPage(page->GetPageId(), false);
}

/**
 * This function is for debug only, you don't need to modify
 * @tparam KeyType
 * @tparam ValueType
 * @tparam KeyComparator
 * @param page
 * @param bpm
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToString(BPlusTreePage *page, BufferPoolManager *bpm) const {
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    std::cout << "Leaf Page: " << leaf->GetPageId() << " parent: " << leaf->GetParentPageId()
              << " next: " << leaf->GetNextPageId() << std::endl;
    for (int i = 0; i < leaf->GetSize(); i++) {
      std::cout << leaf->KeyAt(i) << ",";
    }
    std::cout << std::endl;
    std::cout << std::endl;
  } else {
    auto *internal = reinterpret_cast<InternalPage *>(page);
    std::cout << "Internal Page: " << internal->GetPageId() << " parent: " << internal->GetParentPageId() << std::endl;
    for (int i = 0; i < internal->GetSize(); i++) {
      std::cout << internal->KeyAt(i) << ": " << internal->ValueAt(i) << ",";
    }
    std::cout << std::endl;
    std::cout << std::endl;
    for (int i = 0; i < internal->GetSize(); i++) {
      ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(internal->ValueAt(i))->GetData()), bpm);
    }
  }
  bpm->UnpinPage(page->GetPageId(), false);
}

template class BPlusTree<GenericKey<4>, RID, GenericComparator<4>>;
template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>>;
template class BPlusTree<GenericKey<16>, RID, GenericComparator<16>>;
template class BPlusTree<GenericKey<32>, RID, GenericComparator<32>>;
template class BPlusTree<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
