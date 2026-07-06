#ifndef STORAGE_LEVELDB_DB_HPDK_BTREE_H_
#define STORAGE_LEVELDB_DB_HPDK_BTREE_H_

#include <stddef.h>

#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "db/hpdk_format.h"
#include "leveldb/slice.h"
#include "leveldb/status.h"

namespace leveldb {
namespace hpdk {

class BPlusTree {
 public:
  explicit BPlusTree(size_t max_keys_per_node = 64);

  BPlusTree(const BPlusTree&) = delete;
  BPlusTree& operator=(const BPlusTree&) = delete;

  ~BPlusTree();

  // Insert a new key or update an existing key.
  Status InsertOrUpdate(const Slice& key, const BTreeAddr& addr);

  // Delete key from B+-tree.
  // Return true if key existed and was removed.
  bool Erase(const Slice& key);

  // Lookup latest address of key.
  bool Lookup(const Slice& key, BTreeAddr* addr) const;

  bool Contains(const Slice& key) const;

  // Used by HPDK dynamic merge.
  //
  // SSTable item:
  //   key -> ValueAddr
  //
  // B+-tree latest item:
  //   key -> BTreeAddr(ValueAddr, sstable_num)
  //
  // If both ValueAddr and sstable_num match, this SSTable item is valid.
  bool IsLatest(const Slice& key,
                const ValueAddr& value_addr,
                uint16_t sstable_num) const;

  // Range scan over leaf linked list.
  std::vector<std::pair<std::string, BTreeAddr> > Scan(
      const Slice& start_key, size_t limit) const;

  // Export all items in key order.
  std::vector<std::pair<std::string, BTreeAddr> > Dump() const;

  void Clear();

  size_t Size() const;
  size_t Height() const;

  // Debug helper. Useful after insert/delete tests.
  bool Validate(std::string* error) const;

 private:
  struct Node {
    explicit Node(bool is_leaf)
        : leaf(is_leaf),
          parent(nullptr),
          next(nullptr),
          prev(nullptr) {}

    bool leaf;
    Node* parent;

    // Leaf node:
    //   keys[i] -> values[i]
    //
    // Internal node:
    //   keys[i] = first key of children[i + 1]
    //
    // Example:
    //   children[0] : key <  keys[0]
    //   children[1] : key >= keys[0] && key < keys[1]
    //   children[2] : key >= keys[1]
    std::vector<std::string> keys;
    std::vector<BTreeAddr> values;
    std::vector<Node*> children;

    // Leaf linked list.
    Node* next;
    Node* prev;
  };

  struct InsertResult {
    InsertResult() : split(false), inserted(false), right(nullptr) {}

    bool split;
    bool inserted;
    Node* right;
  };

 private:
  InsertResult InsertInternal(Node* node,
                              const std::string& key,
                              const BTreeAddr& addr);

  InsertResult SplitLeaf(Node* leaf);
  InsertResult SplitInternal(Node* node);

  void RebalanceLeaf(Node* leaf);
  void RebalanceInternal(Node* node);

  void BorrowFromLeftLeaf(Node* leaf, Node* left);
  void BorrowFromRightLeaf(Node* leaf, Node* right);
  void MergeLeafIntoLeft(Node* left, Node* leaf);
  void MergeRightLeafIntoLeaf(Node* leaf, Node* right);

  void BorrowFromLeftInternal(Node* node, Node* left);
  void BorrowFromRightInternal(Node* node, Node* right);
  void MergeInternalIntoLeft(Node* left, Node* node);
  void MergeRightInternalIntoNode(Node* node, Node* right);

  Node* FindLeaf(const std::string& key) const;
  Node* LeftMostLeaf() const;

  size_t ChildIndex(Node* parent, Node* child) const;

  size_t MinLeafKeys() const;
  size_t MinInternalChildren() const;

  static size_t LowerBound(const std::vector<std::string>& keys,
                           const std::string& key);

  static size_t UpperBound(const std::vector<std::string>& keys,
                           const std::string& key);

  static std::string FirstKey(Node* node);
  static bool HasAnyKey(Node* node);

  static void RebuildInternalKeys(Node* node);
  static void DeleteSubtree(Node* node);

  void RefreshAncestors(Node* node);

  size_t HeightNoLock() const;

  bool ValidateNode(Node* node,
                    bool is_root,
                    int depth,
                    int* leaf_depth,
                    size_t* count,
                    const std::string* lower_bound,
                    const std::string* upper_bound,
                    std::string* error) const;

  bool ValidateLeafLinks(size_t expected_count, std::string* error) const;

 private:
  mutable std::mutex mu_;

  Node* root_;
  size_t max_keys_per_node_;
  size_t size_;
};

}  // namespace hpdk
}  // namespace leveldb

#endif  // STORAGE_LEVELDB_DB_HPDK_BTREE_H_