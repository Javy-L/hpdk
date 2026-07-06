#ifndef STORAGE_LEVELDB_DB_HPDK_PM_MANAGER_H_
#define STORAGE_LEVELDB_DB_HPDK_PM_MANAGER_H_

#include <stdint.h>
#include <stddef.h>

#include <mutex>
#include <string>
#include <vector>

#include "db/hpdk_format.h"
#include "leveldb/slice.h"
#include "leveldb/status.h"

namespace leveldb {
namespace hpdk {

class PMManager {
 public:
  static const uint32_t kDefaultPoolSize = 128 * 1024 * 1024;
  static const uint32_t kPoolHeaderSize = 64;

  explicit PMManager(const std::string& dbname,
                     uint32_t pool_size = kDefaultPoolSize);

  PMManager(const PMManager&) = delete;
  PMManager& operator=(const PMManager&) = delete;

  ~PMManager();

  Status Open();
  Status Close();

  Status Append(const Slice& value, ValueAddr* addr);
  Status Read(const ValueAddr& addr, std::string* value) const;

  // HPDK VLog GC:
  // Mark one VLog record invalid and decrement pool.valid_items.
  // This function is idempotent. Invalidating the same record twice is OK.
  Status Invalidate(const ValueAddr& addr);

  uint32_t pool_size() const { return pool_size_; }
  uint16_t current_pool_num() const;

 private:
  struct Pool {
    uint16_t pool_num;
    std::string path;
    char* base;
    size_t mapped_len;
    int is_pmem;
    uint32_t write_offset;
    uint64_t total_items;
    uint64_t valid_items;

    Pool()
        : pool_num(0),
          base(nullptr),
          mapped_len(0),
          is_pmem(0),
          write_offset(0),
          total_items(0),
          valid_items(0) {}
  };

  Status CreatePoolDir();
  Status RecoverPools();
  Status AllocateNewPool();
  Status MapPool(uint16_t pool_num, bool create_new, Pool** pool);
  Status InitPoolHeader(Pool* pool);
  Status LoadPoolHeader(Pool* pool);
  Status RebuildPoolStats(Pool* pool);
  Status PersistPoolHeader(Pool* pool);
  Status Persist(Pool* pool, const void* addr, size_t n) const;

  Status ReusePool(Pool* pool);
  Pool* FindReusablePool() const;

  bool IsRecordValid(Pool* pool, uint32_t offset) const;
  Status SetRecordValid(Pool* pool, uint32_t offset, bool valid);

  std::string PoolFileName(uint16_t pool_num) const;
  bool PoolFileExists(uint16_t pool_num) const;
  void ListExistingPools(std::vector<uint16_t>* pools) const;

  Pool* GetPool(uint16_t pool_num) const;

 private:
  std::string dbname_;
  std::string pool_dir_;
  uint32_t pool_size_;

  mutable std::mutex mu_;
  bool opened_;
  std::vector<Pool*> pools_;
  Pool* current_;
};


}  // namespace hpdk
}  // namespace leveldb

#endif  // STORAGE_LEVELDB_DB_HPDK_PM_MANAGER_H_