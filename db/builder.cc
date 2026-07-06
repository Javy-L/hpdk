// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "db/builder.h"

#include "db/dbformat.h"
#include "db/filename.h"
#include "db/table_cache.h"
#include "db/version_edit.h"
#include "leveldb/db.h"
#include "leveldb/env.h"
#include "leveldb/iterator.h"

#include "db/hpdk_btree.h"
#include "db/hpdk_format.h"
#include "db/hpdk_pm_manager.h"
#include "util/logging.h"

namespace leveldb {

  namespace {

struct HPDKFlushIndexUpdate {
  std::string user_key;
  bool deletion;
  leveldb::hpdk::ValueAddr value_addr;

  HPDKFlushIndexUpdate()
      : deletion(false), value_addr() {}

  HPDKFlushIndexUpdate(const std::string& k,
                       bool d,
                       const leveldb::hpdk::ValueAddr& a)
      : user_key(k), deletion(d), value_addr(a) {}
};

uint16_t HPDKSSTableNumFromFileNumber(uint64_t file_number) {
  // HPDK paper uses a 2-byte version / pool number field in B+-tree.
  // LevelDB file number is uint64_t, so we compress it into 16 bits.
  //
  // For normal experiments this is enough. If you create more than 65535
  // SSTables, this may wrap and affect IsLatest() during merge.
  uint64_t v = file_number % leveldb::hpdk::kInvalidSSTableNum;
  return static_cast<uint16_t>(v);
}

bool CollectHPDKFlushIndexUpdate(
    const leveldb::Slice& internal_key,
    const leveldb::Slice& value,
    std::string* last_user_key,
    bool* has_last_user_key,
    std::vector<HPDKFlushIndexUpdate>* updates,
    std::vector<leveldb::hpdk::ValueAddr>* obsolete_addrs,
    leveldb::Status* status) {
  leveldb::ParsedInternalKey parsed;

  if (!leveldb::ParseInternalKey(internal_key, &parsed)) {
    *status = leveldb::Status::Corruption(
        "bad internal key during HPDK flush indexing");
    return false;
  }

  std::string user_key = parsed.user_key.ToString();

  // Same user key appears again in the same MemTable.
  // Since MemTable order is sequence-descending for the same user key,
  // this record is an older version and its VLog value can be invalidated.
  if (*has_last_user_key && user_key == *last_user_key) {
    if (parsed.type == leveldb::kTypeValue) {
      leveldb::hpdk::ValueAddr old_addr;
      if (!leveldb::hpdk::DecodeSSTValue(value, &old_addr)) {
        *status = leveldb::Status::Corruption(
            "HPDK flush found old value that is not a 6-byte ValueAddr");
        return false;
      }

      obsolete_addrs->push_back(old_addr);
    }

    return true;
  }

  *last_user_key = user_key;
  *has_last_user_key = true;

  if (parsed.type == leveldb::kTypeDeletion) {
    updates->push_back(HPDKFlushIndexUpdate(user_key,
                                            true,
                                            leveldb::hpdk::ValueAddr()));
    return true;
  }

  if (parsed.type != leveldb::kTypeValue) {
    return true;
  }

  leveldb::hpdk::ValueAddr addr;
  if (!leveldb::hpdk::DecodeSSTValue(value, &addr)) {
    *status = leveldb::Status::Corruption(
        "HPDK flush found value that is not a 6-byte ValueAddr");
    return false;
  }

  updates->push_back(HPDKFlushIndexUpdate(user_key, false, addr));
  return true;
}



leveldb::Status ApplyHPDKFlushIndexUpdates(
    leveldb::hpdk::BPlusTree* btree,
    leveldb::hpdk::PMManager* pm_manager,
    uint64_t file_number,
    const std::vector<HPDKFlushIndexUpdate>& updates,
    const std::vector<leveldb::hpdk::ValueAddr>& obsolete_addrs) {
  if (btree == nullptr) {
    return leveldb::Status::OK();
  }

  uint16_t sstable_num =
      leveldb::hpdk::SSTableNumFromFileNumber(file_number);

  // First invalidate obsolete values inside the same flushed MemTable.
  if (pm_manager != nullptr) {
    for (size_t i = 0; i < obsolete_addrs.size(); i++) {
      leveldb::Status s = pm_manager->Invalidate(obsolete_addrs[i]);
      if (!s.ok() && !s.IsNotFound()) {
        return s;
      }
    }
  }

  for (size_t i = 0; i < updates.size(); i++) {
    const HPDKFlushIndexUpdate& u = updates[i];

    // Invalidate previous latest value from B+-tree.
    // This handles update/delete across different flushed SSTables.
    if (pm_manager != nullptr) {
      leveldb::hpdk::BTreeAddr old_addr;

      if (btree->Lookup(leveldb::Slice(u.user_key), &old_addr) &&
          old_addr.IsValid()) {
        if (u.deletion || old_addr.value_addr != u.value_addr) {
          leveldb::Status s = pm_manager->Invalidate(old_addr.value_addr);
          if (!s.ok() && !s.IsNotFound()) {
            return s;
          }
        }
      }
    }

    if (u.deletion) {
      leveldb::hpdk::BTreeAddr tombstone(
          leveldb::hpdk::ValueAddr(),
          sstable_num);

      leveldb::Status s = btree->InsertOrUpdate(leveldb::Slice(u.user_key),
                                                tombstone);
      if (!s.ok()) {
        return s;
      }
    } else {
      leveldb::hpdk::BTreeAddr baddr(u.value_addr, sstable_num);

      leveldb::Status s = btree->InsertOrUpdate(leveldb::Slice(u.user_key),
                                                baddr);
      if (!s.ok()) {
        return s;
      }
    }
  }

  return leveldb::Status::OK();
}

  }  // namespace

//   Status BuildTable(const std::string& dbname, Env* env, const Options& options,
//                   TableCache* table_cache, Iterator* iter, FileMetaData* meta) {
//   Status s;
//   meta->file_size = 0;
//   iter->SeekToFirst();

//   std::string fname = TableFileName(dbname, meta->number);
//   if (iter->Valid()) {
//     WritableFile* file;
//     s = env->NewWritableFile(fname, &file);
//     if (!s.ok()) {
//       return s;
//     }

//     TableBuilder* builder = new TableBuilder(options, file);
//     meta->smallest.DecodeFrom(iter->key());
//     Slice key;
//     for (; iter->Valid(); iter->Next()) {
//       key = iter->key();
//       builder->Add(key, iter->value());
//     }
//     if (!key.empty()) {
//       meta->largest.DecodeFrom(key);
//     }

//     // Finish and check for builder errors
//     s = builder->Finish();
//     if (s.ok()) {
//       meta->file_size = builder->FileSize();
//       assert(meta->file_size > 0);
//     }
//     delete builder;

//     // Finish and check for file errors
//     if (s.ok()) {
//       s = file->Sync();
//     }
//     if (s.ok()) {
//       s = file->Close();
//     }
//     delete file;
//     file = nullptr;

//     if (s.ok()) {
//       // Verify that the table is usable
//       Iterator* it = table_cache->NewIterator(ReadOptions(), meta->number,
//                                               meta->file_size);
//       s = it->status();
//       delete it;
//     }
//   }

//   // Check for input iterator errors
//   if (!iter->status().ok()) {
//     s = iter->status();
//   }

//   if (s.ok() && meta->file_size > 0) {
//     // Keep it
//   } else {
//     env->RemoveFile(fname);
//   }
//   return s;
// }


  Status BuildTable(const std::string& dbname, Env* env,
                  const Options& options, TableCache* table_cache,
                  Iterator* iter, FileMetaData* meta,
                  hpdk::BPlusTree* hpdk_btree,
                  hpdk::PMManager* hpdk_pm_manager,
                  bool hpdk_kv_separation) {
    std::vector<HPDKFlushIndexUpdate> hpdk_index_updates;
    std::string hpdk_last_user_key;
    std::vector<leveldb::hpdk::ValueAddr> hpdk_obsolete_addrs;
    bool hpdk_has_last_user_key = false;
    Status s;
  meta->file_size = 0;
  iter->SeekToFirst();

  std::string fname = TableFileName(dbname, meta->number);
  if (iter->Valid()) {
    WritableFile* file;
    s = env->NewWritableFile(fname, &file);
    if (!s.ok()) {
      return s;
    }

    TableBuilder* builder = new TableBuilder(options, file);
    meta->smallest.DecodeFrom(iter->key());
    Slice key;
for (; iter->Valid(); iter->Next()) {
  key = iter->key();

  if (hpdk_kv_separation && hpdk_btree != nullptr) {
    Status index_status;
    bool ok = CollectHPDKFlushIndexUpdate(
    key,
    iter->value(),
    &hpdk_last_user_key,
    &hpdk_has_last_user_key,
    &hpdk_index_updates,
    &hpdk_obsolete_addrs,
    &index_status);

    if (!ok) {
      s = index_status;
      break;
    }
  }

  builder->Add(key, iter->value());
}
if (!key.empty()) {
  meta->largest.DecodeFrom(key);
}

if (s.ok()) {
  s = builder->Finish();
} else {
  builder->Abandon();
}
    if (s.ok()) {
      meta->file_size = builder->FileSize();
      assert(meta->file_size > 0);
    }
    delete builder;

    // Finish and check for file errors
    if (s.ok()) {
      s = file->Sync();
    }
    if (s.ok()) {
      s = file->Close();
    }
    delete file;
    file = nullptr;

    if (s.ok()) {
      // Verify that the table is usable
      Iterator* it = table_cache->NewIterator(ReadOptions(), meta->number,
                                              meta->file_size);
      s = it->status();
      delete it;
    }
    if (s.ok() && hpdk_kv_separation && hpdk_btree != nullptr) {
  s = ApplyHPDKFlushIndexUpdates(hpdk_btree,
                               hpdk_pm_manager,
                               meta->number,
                               hpdk_index_updates,
                               hpdk_obsolete_addrs);

  if (s.ok()) {
    Log(options.info_log,
        "HPDK flush index built for table #%llu: %zu updates",
        static_cast<unsigned long long>(meta->number),
        hpdk_index_updates.size());
  }
}
  }

  // Check for input iterator errors
  if (!iter->status().ok()) {
    s = iter->status();
  }

  if (s.ok() && meta->file_size > 0) {
    // Keep it
  } else {
    env->RemoveFile(fname);
  }
  return s;
}

}  // namespace leveldb
