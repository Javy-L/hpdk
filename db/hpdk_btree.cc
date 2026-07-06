#include "db/hpdk_btree.h"

#include <algorithm>
#include <assert.h>
#include <stdio.h>

namespace leveldb {
namespace hpdk {

BPlusTree::BPlusTree(size_t max_keys_per_node)
    : root_(new Node(true)),
      max_keys_per_node_(max_keys_per_node),
      size_(0) {
  if (max_keys_per_node_ < 3) {
    max_keys_per_node_ = 3;
  }
}

BPlusTree::~BPlusTree() {
  DeleteSubtree(root_);
  root_ = nullptr;
}

Status BPlusTree::InsertOrUpdate(const Slice& key, const BTreeAddr& addr) {
  std::lock_guard<std::mutex> lock(mu_);

  std::string key_copy = key.ToString();

  InsertResult result = InsertInternal(root_, key_copy, addr);

  if (result.split) {
    Node* new_root = new Node(false);

    new_root->children.push_back(root_);
    new_root->children.push_back(result.right);

    root_->parent = new_root;
    result.right->parent = new_root;

    RebuildInternalKeys(new_root);

    root_ = new_root;
  }

  return Status::OK();
}

bool BPlusTree::Erase(const Slice& key) {
  std::lock_guard<std::mutex> lock(mu_);

  if (root_ == nullptr || size_ == 0) {
    return false;
  }

  std::string key_copy = key.ToString();
  Node* leaf = FindLeaf(key_copy);

  if (leaf == nullptr) {
    return false;
  }

  size_t index = LowerBound(leaf->keys, key_copy);
  if (index >= leaf->keys.size() || leaf->keys[index] != key_copy) {
    return false;
  }

  leaf->keys.erase(leaf->keys.begin() + index);
  leaf->values.erase(leaf->values.begin() + index);
  size_--;

  if (leaf == root_) {
    return true;
  }

  RebalanceLeaf(leaf);
  return true;
}

bool BPlusTree::Lookup(const Slice& key, BTreeAddr* addr) const {
  std::lock_guard<std::mutex> lock(mu_);

  if (root_ == nullptr || size_ == 0) {
    return false;
  }

  std::string key_copy = key.ToString();
  Node* leaf = FindLeaf(key_copy);

  if (leaf == nullptr) {
    return false;
  }

  size_t index = LowerBound(leaf->keys, key_copy);

  if (index >= leaf->keys.size() || leaf->keys[index] != key_copy) {
    return false;
  }

  if (addr != nullptr) {
    *addr = leaf->values[index];
  }

  return true;
}

bool BPlusTree::Contains(const Slice& key) const {
  return Lookup(key, nullptr);
}

bool BPlusTree::IsLatest(const Slice& key,
                         const ValueAddr& value_addr,
                         uint16_t sstable_num) const {
  BTreeAddr latest;

  if (!Lookup(key, &latest)) {
    return false;
  }

  return latest.value_addr == value_addr &&
         latest.sstable_num == sstable_num;
}

std::vector<std::pair<std::string, BTreeAddr> > BPlusTree::Scan(
    const Slice& start_key, size_t limit) const {
  std::lock_guard<std::mutex> lock(mu_);

  std::vector<std::pair<std::string, BTreeAddr> > result;

  if (limit == 0 || root_ == nullptr || size_ == 0) {
    return result;
  }

  std::string start = start_key.ToString();
  Node* leaf = FindLeaf(start);

  if (leaf == nullptr) {
    return result;
  }

  size_t index = LowerBound(leaf->keys, start);

  while (leaf != nullptr && result.size() < limit) {
    while (index < leaf->keys.size() && result.size() < limit) {
      result.push_back(std::make_pair(leaf->keys[index],
                                      leaf->values[index]));
      index++;
    }

    leaf = leaf->next;
    index = 0;
  }

  return result;
}

std::vector<std::pair<std::string, BTreeAddr> > BPlusTree::Dump() const {
  std::lock_guard<std::mutex> lock(mu_);

  std::vector<std::pair<std::string, BTreeAddr> > result;

  Node* leaf = LeftMostLeaf();
  while (leaf != nullptr) {
    for (size_t i = 0; i < leaf->keys.size(); i++) {
      result.push_back(std::make_pair(leaf->keys[i], leaf->values[i]));
    }
    leaf = leaf->next;
  }

  return result;
}

void BPlusTree::Clear() {
  std::lock_guard<std::mutex> lock(mu_);

  DeleteSubtree(root_);
  root_ = new Node(true);
  size_ = 0;
}

size_t BPlusTree::Size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return size_;
}

size_t BPlusTree::Height() const {
  std::lock_guard<std::mutex> lock(mu_);
  return HeightNoLock();
}

bool BPlusTree::Validate(std::string* error) const {
  std::lock_guard<std::mutex> lock(mu_);

  if (root_ == nullptr) {
    if (error != nullptr) {
      *error = "root is null";
    }
    return false;
  }

  int leaf_depth = -1;
  size_t count = 0;

  bool ok = ValidateNode(root_,
                         true,
                         0,
                         &leaf_depth,
                         &count,
                         nullptr,
                         nullptr,
                         error);
  if (!ok) {
    return false;
  }

  if (count != size_) {
    if (error != nullptr) {
      char buf[128];
      snprintf(buf, sizeof(buf), "size mismatch: tree=%zu counted=%zu",
               size_, count);
      *error = buf;
    }
    return false;
  }

  return ValidateLeafLinks(count, error);
}

BPlusTree::InsertResult BPlusTree::InsertInternal(
    Node* node, const std::string& key, const BTreeAddr& addr) {
  InsertResult result;

  if (node->leaf) {
    size_t index = LowerBound(node->keys, key);

    if (index < node->keys.size() && node->keys[index] == key) {
      node->values[index] = addr;
      result.inserted = false;
      return result;
    }

    node->keys.insert(node->keys.begin() + index, key);
    node->values.insert(node->values.begin() + index, addr);

    size_++;
    result.inserted = true;

    if (node->keys.size() > max_keys_per_node_) {
      return SplitLeaf(node);
    }

    return result;
  }

  size_t child_index = UpperBound(node->keys, key);
  assert(child_index < node->children.size());

  InsertResult child_result =
      InsertInternal(node->children[child_index], key, addr);

  result.inserted = child_result.inserted;

  if (!child_result.split) {
    RebuildInternalKeys(node);
    return result;
  }

  Node* right_child = child_result.right;
  right_child->parent = node;

  node->children.insert(node->children.begin() + child_index + 1,
                        right_child);

  RebuildInternalKeys(node);

  if (node->keys.size() > max_keys_per_node_) {
    InsertResult split_result = SplitInternal(node);
    split_result.inserted = child_result.inserted;
    return split_result;
  }

  return result;
}

BPlusTree::InsertResult BPlusTree::SplitLeaf(Node* leaf) {
  InsertResult result;

  Node* right = new Node(true);
  right->parent = leaf->parent;

  size_t mid = leaf->keys.size() / 2;

  right->keys.assign(leaf->keys.begin() + mid, leaf->keys.end());
  right->values.assign(leaf->values.begin() + mid, leaf->values.end());

  leaf->keys.erase(leaf->keys.begin() + mid, leaf->keys.end());
  leaf->values.erase(leaf->values.begin() + mid, leaf->values.end());

  right->next = leaf->next;
  right->prev = leaf;

  if (leaf->next != nullptr) {
    leaf->next->prev = right;
  }

  leaf->next = right;

  result.split = true;
  result.inserted = true;
  result.right = right;

  return result;
}

BPlusTree::InsertResult BPlusTree::SplitInternal(Node* node) {
  InsertResult result;

  Node* right = new Node(false);
  right->parent = node->parent;

  size_t total_children = node->children.size();
  size_t mid_child = total_children / 2;

  right->children.assign(node->children.begin() + mid_child,
                         node->children.end());

  node->children.erase(node->children.begin() + mid_child,
                       node->children.end());

  for (size_t i = 0; i < right->children.size(); i++) {
    right->children[i]->parent = right;
  }

  RebuildInternalKeys(node);
  RebuildInternalKeys(right);

  result.split = true;
  result.inserted = true;
  result.right = right;

  return result;
}

void BPlusTree::RebalanceLeaf(Node* leaf) {
  if (leaf == root_) {
    return;
  }

  if (leaf->keys.size() >= MinLeafKeys()) {
    RefreshAncestors(leaf);
    return;
  }

  Node* parent = leaf->parent;
  assert(parent != nullptr);

  size_t index = ChildIndex(parent, leaf);

  Node* left = nullptr;
  Node* right = nullptr;

  if (index > 0) {
    left = parent->children[index - 1];
  }

  if (index + 1 < parent->children.size()) {
    right = parent->children[index + 1];
  }

  if (left != nullptr && left->leaf &&
      left->keys.size() > MinLeafKeys()) {
    BorrowFromLeftLeaf(leaf, left);
    RebuildInternalKeys(parent);
    RefreshAncestors(parent);
    return;
  }

  if (right != nullptr && right->leaf &&
      right->keys.size() > MinLeafKeys()) {
    BorrowFromRightLeaf(leaf, right);
    RebuildInternalKeys(parent);
    RefreshAncestors(parent);
    return;
  }

  if (left != nullptr && left->leaf) {
    MergeLeafIntoLeft(left, leaf);
    parent->children.erase(parent->children.begin() + index);
    delete leaf;

    RebuildInternalKeys(parent);
    RebalanceInternal(parent);
    return;
  }

  if (right != nullptr && right->leaf) {
    MergeRightLeafIntoLeaf(leaf, right);
    parent->children.erase(parent->children.begin() + index + 1);
    delete right;

    RebuildInternalKeys(parent);
    RebalanceInternal(parent);
    return;
  }
}

void BPlusTree::RebalanceInternal(Node* node) {
  if (node == nullptr) {
    return;
  }

  if (node == root_) {
    if (!node->leaf && node->children.size() == 1) {
      Node* old_root = node;
      Node* new_root = node->children[0];

      new_root->parent = nullptr;
      old_root->children.clear();

      root_ = new_root;
      delete old_root;
      return;
    }

    if (!node->leaf) {
      RebuildInternalKeys(node);
    }

    return;
  }

  if (node->children.size() >= MinInternalChildren()) {
    RebuildInternalKeys(node);
    RefreshAncestors(node);
    return;
  }

  Node* parent = node->parent;
  assert(parent != nullptr);

  size_t index = ChildIndex(parent, node);

  Node* left = nullptr;
  Node* right = nullptr;

  if (index > 0) {
    left = parent->children[index - 1];
  }

  if (index + 1 < parent->children.size()) {
    right = parent->children[index + 1];
  }

  if (left != nullptr && !left->leaf &&
      left->children.size() > MinInternalChildren()) {
    BorrowFromLeftInternal(node, left);

    RebuildInternalKeys(left);
    RebuildInternalKeys(node);
    RebuildInternalKeys(parent);
    RefreshAncestors(parent);
    return;
  }

  if (right != nullptr && !right->leaf &&
      right->children.size() > MinInternalChildren()) {
    BorrowFromRightInternal(node, right);

    RebuildInternalKeys(right);
    RebuildInternalKeys(node);
    RebuildInternalKeys(parent);
    RefreshAncestors(parent);
    return;
  }

  if (left != nullptr && !left->leaf) {
    MergeInternalIntoLeft(left, node);
    parent->children.erase(parent->children.begin() + index);
    delete node;

    RebuildInternalKeys(left);
    RebuildInternalKeys(parent);
    RebalanceInternal(parent);
    return;
  }

  if (right != nullptr && !right->leaf) {
    MergeRightInternalIntoNode(node, right);
    parent->children.erase(parent->children.begin() + index + 1);
    delete right;

    RebuildInternalKeys(node);
    RebuildInternalKeys(parent);
    RebalanceInternal(parent);
    return;
  }
}

void BPlusTree::BorrowFromLeftLeaf(Node* leaf, Node* left) {
  assert(leaf != nullptr);
  assert(left != nullptr);
  assert(leaf->leaf);
  assert(left->leaf);
  assert(!left->keys.empty());

  leaf->keys.insert(leaf->keys.begin(), left->keys.back());
  leaf->values.insert(leaf->values.begin(), left->values.back());

  left->keys.pop_back();
  left->values.pop_back();
}

void BPlusTree::BorrowFromRightLeaf(Node* leaf, Node* right) {
  assert(leaf != nullptr);
  assert(right != nullptr);
  assert(leaf->leaf);
  assert(right->leaf);
  assert(!right->keys.empty());

  leaf->keys.push_back(right->keys.front());
  leaf->values.push_back(right->values.front());

  right->keys.erase(right->keys.begin());
  right->values.erase(right->values.begin());
}

void BPlusTree::MergeLeafIntoLeft(Node* left, Node* leaf) {
  assert(left != nullptr);
  assert(leaf != nullptr);
  assert(left->leaf);
  assert(leaf->leaf);

  left->keys.insert(left->keys.end(), leaf->keys.begin(), leaf->keys.end());
  left->values.insert(left->values.end(),
                      leaf->values.begin(),
                      leaf->values.end());

  left->next = leaf->next;

  if (leaf->next != nullptr) {
    leaf->next->prev = left;
  }

  leaf->next = nullptr;
  leaf->prev = nullptr;
}

void BPlusTree::MergeRightLeafIntoLeaf(Node* leaf, Node* right) {
  assert(leaf != nullptr);
  assert(right != nullptr);
  assert(leaf->leaf);
  assert(right->leaf);

  leaf->keys.insert(leaf->keys.end(), right->keys.begin(), right->keys.end());
  leaf->values.insert(leaf->values.end(),
                      right->values.begin(),
                      right->values.end());

  leaf->next = right->next;

  if (right->next != nullptr) {
    right->next->prev = leaf;
  }

  right->next = nullptr;
  right->prev = nullptr;
}

void BPlusTree::BorrowFromLeftInternal(Node* node, Node* left) {
  assert(node != nullptr);
  assert(left != nullptr);
  assert(!node->leaf);
  assert(!left->leaf);
  assert(!left->children.empty());

  Node* child = left->children.back();
  left->children.pop_back();

  child->parent = node;
  node->children.insert(node->children.begin(), child);
}

void BPlusTree::BorrowFromRightInternal(Node* node, Node* right) {
  assert(node != nullptr);
  assert(right != nullptr);
  assert(!node->leaf);
  assert(!right->leaf);
  assert(!right->children.empty());

  Node* child = right->children.front();
  right->children.erase(right->children.begin());

  child->parent = node;
  node->children.push_back(child);
}

void BPlusTree::MergeInternalIntoLeft(Node* left, Node* node) {
  assert(left != nullptr);
  assert(node != nullptr);
  assert(!left->leaf);
  assert(!node->leaf);

  for (size_t i = 0; i < node->children.size(); i++) {
    Node* child = node->children[i];
    child->parent = left;
    left->children.push_back(child);
  }

  node->children.clear();
}

void BPlusTree::MergeRightInternalIntoNode(Node* node, Node* right) {
  assert(node != nullptr);
  assert(right != nullptr);
  assert(!node->leaf);
  assert(!right->leaf);

  for (size_t i = 0; i < right->children.size(); i++) {
    Node* child = right->children[i];
    child->parent = node;
    node->children.push_back(child);
  }

  right->children.clear();
}

BPlusTree::Node* BPlusTree::FindLeaf(const std::string& key) const {
  Node* node = root_;

  while (node != nullptr && !node->leaf) {
    size_t child_index = UpperBound(node->keys, key);
    assert(child_index < node->children.size());
    node = node->children[child_index];
  }

  return node;
}

BPlusTree::Node* BPlusTree::LeftMostLeaf() const {
  Node* node = root_;

  if (node == nullptr) {
    return nullptr;
  }

  while (!node->leaf) {
    if (node->children.empty()) {
      return nullptr;
    }
    node = node->children[0];
  }

  return node;
}

size_t BPlusTree::ChildIndex(Node* parent, Node* child) const {
  assert(parent != nullptr);
  assert(child != nullptr);

  for (size_t i = 0; i < parent->children.size(); i++) {
    if (parent->children[i] == child) {
      return i;
    }
  }

  assert(false);
  return 0;
}

size_t BPlusTree::MinLeafKeys() const {
  return (max_keys_per_node_ + 1) / 2;
}

size_t BPlusTree::MinInternalChildren() const {
  // Internal node max children = max_keys_per_node_ + 1.
  // Minimum children = ceil(max_children / 2).
  return (max_keys_per_node_ + 2) / 2;
}

size_t BPlusTree::LowerBound(const std::vector<std::string>& keys,
                             const std::string& key) {
  return static_cast<size_t>(
      std::lower_bound(keys.begin(), keys.end(), key) - keys.begin());
}

size_t BPlusTree::UpperBound(const std::vector<std::string>& keys,
                             const std::string& key) {
  return static_cast<size_t>(
      std::upper_bound(keys.begin(), keys.end(), key) - keys.begin());
}

std::string BPlusTree::FirstKey(Node* node) {
  assert(node != nullptr);

  Node* cur = node;

  while (!cur->leaf) {
    assert(!cur->children.empty());
    cur = cur->children[0];
  }

  assert(!cur->keys.empty());
  return cur->keys.front();
}

bool BPlusTree::HasAnyKey(Node* node) {
  if (node == nullptr) {
    return false;
  }

  if (node->leaf) {
    return !node->keys.empty();
  }

  for (size_t i = 0; i < node->children.size(); i++) {
    if (HasAnyKey(node->children[i])) {
      return true;
    }
  }

  return false;
}

void BPlusTree::RebuildInternalKeys(Node* node) {
  assert(node != nullptr);

  if (node->leaf) {
    return;
  }

  node->keys.clear();

  if (node->children.size() <= 1) {
    return;
  }

  for (size_t i = 1; i < node->children.size(); i++) {
    assert(HasAnyKey(node->children[i]));
    node->keys.push_back(FirstKey(node->children[i]));
  }
}

void BPlusTree::DeleteSubtree(Node* node) {
  if (node == nullptr) {
    return;
  }

  if (!node->leaf) {
    for (size_t i = 0; i < node->children.size(); i++) {
      DeleteSubtree(node->children[i]);
    }
  }

  delete node;
}

void BPlusTree::RefreshAncestors(Node* node) {
  Node* cur = node;

  while (cur != nullptr && cur->parent != nullptr) {
    Node* parent = cur->parent;
    RebuildInternalKeys(parent);
    cur = parent;
  }
}

size_t BPlusTree::HeightNoLock() const {
  size_t height = 0;
  Node* node = root_;

  while (node != nullptr) {
    height++;

    if (node->leaf) {
      break;
    }

    if (node->children.empty()) {
      break;
    }

    node = node->children[0];
  }

  return height;
}

bool BPlusTree::ValidateNode(Node* node,
                             bool is_root,
                             int depth,
                             int* leaf_depth,
                             size_t* count,
                             const std::string* lower_bound,
                             const std::string* upper_bound,
                             std::string* error) const {
  if (node == nullptr) {
    if (error != nullptr) {
      *error = "null node";
    }
    return false;
  }

  for (size_t i = 1; i < node->keys.size(); i++) {
    if (!(node->keys[i - 1] < node->keys[i])) {
      if (error != nullptr) {
        *error = "keys are not strictly ordered";
      }
      return false;
    }
  }

  if (node->keys.size() > max_keys_per_node_) {
    if (error != nullptr) {
      *error = "node has too many keys";
    }
    return false;
  }

  if (node->leaf) {
    if (node->values.size() != node->keys.size()) {
      if (error != nullptr) {
        *error = "leaf values size mismatch";
      }
      return false;
    }

    if (!is_root && node->keys.size() < MinLeafKeys()) {
      if (error != nullptr) {
        *error = "leaf underflow";
      }
      return false;
    }

    for (size_t i = 0; i < node->keys.size(); i++) {
      const std::string& key = node->keys[i];

      if (lower_bound != nullptr && key < *lower_bound) {
        if (error != nullptr) {
          *error = "leaf key smaller than lower bound";
        }
        return false;
      }

      if (upper_bound != nullptr && !(key < *upper_bound)) {
        if (error != nullptr) {
          *error = "leaf key greater than or equal to upper bound";
        }
        return false;
      }
    }

    if (*leaf_depth == -1) {
      *leaf_depth = depth;
    } else if (*leaf_depth != depth) {
      if (error != nullptr) {
        *error = "leaves are not at the same depth";
      }
      return false;
    }

    *count += node->keys.size();
    return true;
  }

  if (node->values.size() != 0) {
    if (error != nullptr) {
      *error = "internal node should not have values";
    }
    return false;
  }

  if (node->children.size() != node->keys.size() + 1) {
    if (error != nullptr) {
      *error = "internal children size mismatch";
    }
    return false;
  }

  if (is_root) {
    if (node->children.size() < 2) {
      if (error != nullptr) {
        *error = "root internal node has less than two children";
      }
      return false;
    }
  } else {
    if (node->children.size() < MinInternalChildren()) {
      if (error != nullptr) {
        *error = "internal node underflow";
      }
      return false;
    }
  }

  if (node->children.size() > max_keys_per_node_ + 1) {
    if (error != nullptr) {
      *error = "internal node has too many children";
    }
    return false;
  }

  for (size_t i = 0; i < node->children.size(); i++) {
    if (node->children[i] == nullptr) {
      if (error != nullptr) {
        *error = "internal child is null";
      }
      return false;
    }

    if (node->children[i]->parent != node) {
      if (error != nullptr) {
        *error = "child parent pointer mismatch";
      }
      return false;
    }
  }

  for (size_t i = 1; i < node->children.size(); i++) {
    std::string first = FirstKey(node->children[i]);
    if (node->keys[i - 1] != first) {
      if (error != nullptr) {
        *error = "internal separator key mismatch";
      }
      return false;
    }
  }

  for (size_t i = 0; i < node->children.size(); i++) {
    const std::string* child_lower = lower_bound;
    const std::string* child_upper = upper_bound;

    if (i > 0) {
      child_lower = &node->keys[i - 1];
    }

    if (i < node->keys.size()) {
      child_upper = &node->keys[i];
    }

    bool ok = ValidateNode(node->children[i],
                           false,
                           depth + 1,
                           leaf_depth,
                           count,
                           child_lower,
                           child_upper,
                           error);
    if (!ok) {
      return false;
    }
  }

  return true;
}

bool BPlusTree::ValidateLeafLinks(size_t expected_count,
                                  std::string* error) const {
  Node* leaf = LeftMostLeaf();

  size_t count = 0;
  Node* prev = nullptr;
  std::string last_key;
  bool has_last = false;

  while (leaf != nullptr) {
    if (!leaf->leaf) {
      if (error != nullptr) {
        *error = "leaf link points to internal node";
      }
      return false;
    }

    if (leaf->prev != prev) {
      if (error != nullptr) {
        *error = "leaf prev pointer mismatch";
      }
      return false;
    }

    for (size_t i = 0; i < leaf->keys.size(); i++) {
      if (has_last && !(last_key < leaf->keys[i])) {
        if (error != nullptr) {
          *error = "leaf linked list order mismatch";
        }
        return false;
      }

      last_key = leaf->keys[i];
      has_last = true;
      count++;
    }

    prev = leaf;
    leaf = leaf->next;
  }

  if (count != expected_count) {
    if (error != nullptr) {
      char buf[128];
      snprintf(buf, sizeof(buf),
               "leaf link count mismatch: expected=%zu actual=%zu",
               expected_count, count);
      *error = buf;
    }
    return false;
  }

  return true;
}

}  // namespace hpdk
}  // namespace leveldb