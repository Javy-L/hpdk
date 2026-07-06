#include "db/hpdk_pm_manager.h"

#include <dirent.h>
#include <errno.h>
#include <libpmem.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>

#include "util/coding.h"

namespace leveldb {
namespace hpdk {

namespace {

const char kPoolMagic[8] = {'H', 'P', 'D', 'K', 'V', 'L', 'G', '\0'};
const uint32_t kPoolVersion = 1;

const size_t kMagicOffset = 0;
const size_t kVersionOffset = 8;
const size_t kPoolNumOffset = 12;
const size_t kPoolSizeOffset = 16;
const size_t kWriteOffsetOffset = 20;
const size_t kTotalItemsOffset = 24;
const size_t kValidItemsOffset = 32;

bool StartsWith(const char* s, const char* prefix) {
  return strncmp(s, prefix, strlen(prefix)) == 0;
}

}  // namespace

PMManager::PMManager(const std::string& dbname, uint32_t pool_size)
    : dbname_(dbname),
      pool_dir_(dbname + "/hpdk_value_pools"),
      pool_size_(pool_size),
      opened_(false),
      current_(nullptr) {}

PMManager::~PMManager() {
  Close();
}

Status PMManager::Open() {
  std::lock_guard<std::mutex> lock(mu_);

  if (opened_) {
    return Status::OK();
  }

  Status s = CreatePoolDir();
  if (!s.ok()) {
    return s;
  }

  s = RecoverPools();
  if (!s.ok()) {
    return s;
  }

  if (pools_.empty()) {
    s = AllocateNewPool();
    if (!s.ok()) {
      return s;
    }
  }

  current_ = pools_.back();
  opened_ = true;
  return Status::OK();
}

Status PMManager::Close() {
  std::lock_guard<std::mutex> lock(mu_);

  for (size_t i = 0; i < pools_.size(); i++) {
    Pool* pool = pools_[i];
    if (pool != nullptr && pool->base != nullptr) {
      PersistPoolHeader(pool);
      pmem_unmap(pool->base, pool->mapped_len);
      pool->base = nullptr;
    }
    delete pool;
  }

  pools_.clear();
  current_ = nullptr;
  opened_ = false;
  return Status::OK();
}

Status PMManager::CreatePoolDir() {
  struct stat st;

  if (stat(dbname_.c_str(), &st) != 0) {
    if (mkdir(dbname_.c_str(), 0755) != 0 && errno != EEXIST) {
      return Status::IOError(dbname_, strerror(errno));
    }
  }

  if (stat(pool_dir_.c_str(), &st) != 0) {
    if (mkdir(pool_dir_.c_str(), 0755) != 0 && errno != EEXIST) {
      return Status::IOError(pool_dir_, strerror(errno));
    }
  }

  return Status::OK();
}

Status PMManager::RecoverPools() {
  std::vector<uint16_t> pool_nums;
  ListExistingPools(&pool_nums);

  std::sort(pool_nums.begin(), pool_nums.end());

  for (size_t i = 0; i < pool_nums.size(); i++) {
    Pool* pool = nullptr;
    Status s = MapPool(pool_nums[i], false, &pool);
    if (!s.ok()) {
      return s;
    }

    s = LoadPoolHeader(pool);
    if (!s.ok()) {
      pmem_unmap(pool->base, pool->mapped_len);
      delete pool;
      return s;
    }

    pools_.push_back(pool);
  }

  return Status::OK();
}

Status PMManager::AllocateNewPool() {
  uint16_t new_pool_num = 0;

  if (!pools_.empty()) {
    uint16_t last = pools_.back()->pool_num;
    if (last >= kInvalidPoolNum - 1) {
      return Status::IOError("too many HPDK PM pools");
    }
    new_pool_num = static_cast<uint16_t>(last + 1);
  }

  Pool* pool = nullptr;
  Status s = MapPool(new_pool_num, true, &pool);
  if (!s.ok()) {
    return s;
  }

  s = InitPoolHeader(pool);
  if (!s.ok()) {
    pmem_unmap(pool->base, pool->mapped_len);
    delete pool;
    return s;
  }

  pools_.push_back(pool);
  current_ = pool;
  return Status::OK();
}

Status PMManager::MapPool(uint16_t pool_num, bool create_new, Pool** result) {
  std::string path = PoolFileName(pool_num);

  size_t mapped_len = 0;
  int is_pmem = 0;

  int flags = create_new ? PMEM_FILE_CREATE : 0;

  char* base = reinterpret_cast<char*>(
      pmem_map_file(path.c_str(), pool_size_, flags, 0666,
                    &mapped_len, &is_pmem));

  if (base == nullptr) {
    return Status::IOError(path, pmem_errormsg());
  }

  if (mapped_len < pool_size_) {
    pmem_unmap(base, mapped_len);
    return Status::Corruption(path, "mapped pool is smaller than expected");
  }

  Pool* pool = new Pool();
  pool->pool_num = pool_num;
  pool->path = path;
  pool->base = base;
  pool->mapped_len = mapped_len;
  pool->is_pmem = is_pmem;

  *result = pool;
  return Status::OK();
}

Status PMManager::InitPoolHeader(Pool* pool) {
  memset(pool->base, 0, kPoolHeaderSize);

  memcpy(pool->base + kMagicOffset, kPoolMagic, sizeof(kPoolMagic));
  EncodeFixed32(pool->base + kVersionOffset, kPoolVersion);
  EncodeFixed16(pool->base + kPoolNumOffset, pool->pool_num);
  EncodeFixed32(pool->base + kPoolSizeOffset, pool_size_);

  pool->write_offset = kPoolHeaderSize;
  pool->total_items = 0;
  pool->valid_items = 0;

  return PersistPoolHeader(pool);
}

Status PMManager::LoadPoolHeader(Pool* pool) {
  if (memcmp(pool->base + kMagicOffset, kPoolMagic, sizeof(kPoolMagic)) != 0) {
    return Status::Corruption(pool->path, "bad HPDK pool magic");
  }

  uint32_t version = DecodeFixed32(pool->base + kVersionOffset);
  if (version != kPoolVersion) {
    return Status::Corruption(pool->path, "unsupported HPDK pool version");
  }

  uint16_t header_pool_num = DecodeFixed16(pool->base + kPoolNumOffset);
  if (header_pool_num != pool->pool_num) {
    return Status::Corruption(pool->path, "pool number mismatch");
  }

  uint32_t header_pool_size = DecodeFixed32(pool->base + kPoolSizeOffset);
  if (header_pool_size != pool_size_) {
    return Status::Corruption(pool->path, "pool size mismatch");
  }

  pool->write_offset = DecodeFixed32(pool->base + kWriteOffsetOffset);
  pool->total_items = DecodeFixed64(pool->base + kTotalItemsOffset);
  pool->valid_items = DecodeFixed64(pool->base + kValidItemsOffset);

  if (pool->write_offset < kPoolHeaderSize ||
      pool->write_offset > pool->mapped_len) {
    return Status::Corruption(pool->path, "bad write offset");
  }

  return RebuildPoolStats(pool);
}

Status PMManager::PersistPoolHeader(Pool* pool) {
  EncodeFixed32(pool->base + kWriteOffsetOffset, pool->write_offset);
  EncodeFixed64(pool->base + kTotalItemsOffset, pool->total_items);
  EncodeFixed64(pool->base + kValidItemsOffset, pool->valid_items);

  return Persist(pool, pool->base, kPoolHeaderSize);
}

Status PMManager::Persist(Pool* pool, const void* addr, size_t n) const {
  if (pool->is_pmem) {
    pmem_persist(addr, n);
  } else {
    if (pmem_msync(addr, n) != 0) {
      return Status::IOError(pool->path, strerror(errno));
    }
  }

  return Status::OK();
}

Status PMManager::Append(const Slice& value, ValueAddr* addr) {
  std::lock_guard<std::mutex> lock(mu_);

  if (!opened_) {
    return Status::IOError("PMManager is not open");
  }

  if (addr == nullptr) {
    return Status::InvalidArgument("addr is null");
  }

  if (value.size() > UINT32_MAX) {
    return Status::InvalidArgument("value is too large");
  }

  size_t record_size = VLogRecordSize(static_cast<uint32_t>(value.size()));

  if (record_size > pool_size_ - kPoolHeaderSize) {
    return Status::InvalidArgument("value is larger than one PM pool");
  }

if (current_ == nullptr ||
    current_->write_offset + record_size > current_->mapped_len) {
  Pool* reusable = FindReusablePool();

  Status s;
  if (reusable != nullptr) {
    s = ReusePool(reusable);
  } else {
    s = AllocateNewPool();
  }

  if (!s.ok()) {
    return s;
  }
}

  Pool* pool = current_;
  uint32_t record_offset = pool->write_offset;
  char* dst = pool->base + record_offset;

EncodeFixed32(dst + kVLogValueSizeOffset,
              static_cast<uint32_t>(value.size()));
dst[kVLogValidOffset] = static_cast<char>(kVLogRecordValid);
dst[kVLogReservedOffset] = 0;
dst[kVLogReservedOffset + 1] = 0;
dst[kVLogReservedOffset + 2] = 0;

memcpy(dst + kVLogHeaderSize, value.data(), value.size());

  Status s = Persist(pool, dst, record_size);
  if (!s.ok()) {
    return s;
  }

  pool->write_offset += static_cast<uint32_t>(record_size);
  pool->total_items++;
  pool->valid_items++;

  s = PersistPoolHeader(pool);
  if (!s.ok()) {
    return s;
  }

  *addr = ValueAddr(pool->pool_num, record_offset);
  return Status::OK();
}

Status PMManager::Read(const ValueAddr& addr, std::string* value) const {
  std::lock_guard<std::mutex> lock(mu_);

  if (!opened_) {
    return Status::IOError("PMManager is not open");
  }

  if (value == nullptr) {
    return Status::InvalidArgument("value is null");
  }

  Pool* pool = GetPool(addr.pool_num);
  if (pool == nullptr) {
    return Status::NotFound("HPDK PM pool not found");
  }

  if (addr.offset < kPoolHeaderSize ||
      addr.offset + kVLogHeaderSize > pool->write_offset) {
    return Status::Corruption("bad HPDK value address");
  }

const char* record = pool->base + addr.offset;

if (static_cast<unsigned char>(
        record[kVLogValidOffset]) != kVLogRecordValid) {
  return Status::NotFound("HPDK VLog record is invalid");
}

uint32_t value_size = DecodeFixed32(record + kVLogValueSizeOffset);

  uint64_t end =
      static_cast<uint64_t>(addr.offset) + kVLogHeaderSize + value_size;

  if (end > pool->write_offset) {
    return Status::Corruption("bad HPDK VLog record size");
  }

  value->assign(record + kVLogHeaderSize, value_size);
  return Status::OK();
}

uint16_t PMManager::current_pool_num() const {
  std::lock_guard<std::mutex> lock(mu_);

  if (current_ == nullptr) {
    return kInvalidPoolNum;
  }

  return current_->pool_num;
}

std::string PMManager::PoolFileName(uint16_t pool_num) const {
  char name[64];
  snprintf(name, sizeof(name), "vlog_pool_%06u", pool_num);
  return pool_dir_ + "/" + name;
}

bool PMManager::PoolFileExists(uint16_t pool_num) const {
  std::string path = PoolFileName(pool_num);
  return access(path.c_str(), F_OK) == 0;
}

void PMManager::ListExistingPools(std::vector<uint16_t>* pools) const {
  DIR* dir = opendir(pool_dir_.c_str());
  if (dir == nullptr) {
    return;
  }

  struct dirent* entry = nullptr;
  while ((entry = readdir(dir)) != nullptr) {
    if (!StartsWith(entry->d_name, "vlog_pool_")) {
      continue;
    }

    unsigned int pool_num = 0;
    if (sscanf(entry->d_name, "vlog_pool_%06u", &pool_num) == 1) {
      if (pool_num < kInvalidPoolNum) {
        pools->push_back(static_cast<uint16_t>(pool_num));
      }
    }
  }

  closedir(dir);
}

PMManager::Pool* PMManager::GetPool(uint16_t pool_num) const {
  for (size_t i = 0; i < pools_.size(); i++) {
    if (pools_[i]->pool_num == pool_num) {
      return pools_[i];
    }
  }

  return nullptr;
}

Status PMManager::RebuildPoolStats(Pool* pool) {
  uint32_t offset = kPoolHeaderSize;
  uint64_t total_items = 0;
  uint64_t valid_items = 0;

  while (offset < pool->write_offset) {
    if (offset + kVLogHeaderSize > pool->write_offset) {
      return Status::Corruption(pool->path, "truncated HPDK VLog header");
    }

    const char* record = pool->base + offset;
    uint32_t value_size = DecodeFixed32(record + kVLogValueSizeOffset);

    uint64_t next =
        static_cast<uint64_t>(offset) + kVLogHeaderSize + value_size;

    if (next > pool->write_offset || next > pool->mapped_len) {
      return Status::Corruption(pool->path, "bad HPDK VLog record size");
    }

    total_items++;

    if (static_cast<unsigned char>(
            record[kVLogValidOffset]) == kVLogRecordValid) {
      valid_items++;
    }

    offset = static_cast<uint32_t>(next);
  }

  pool->total_items = total_items;
  pool->valid_items = valid_items;

  return PersistPoolHeader(pool);
}

Status PMManager::Invalidate(const ValueAddr& addr) {
  std::lock_guard<std::mutex> lock(mu_);

  if (!opened_) {
    return Status::IOError("PMManager is not open");
  }

  if (!addr.IsValid()) {
    return Status::OK();
  }

  Pool* pool = GetPool(addr.pool_num);
  if (pool == nullptr) {
    return Status::NotFound("HPDK PM pool not found");
  }

  if (addr.offset < kPoolHeaderSize ||
      addr.offset + kVLogHeaderSize > pool->write_offset) {
    return Status::Corruption("bad HPDK value address during invalidate");
  }

  const char* record = pool->base + addr.offset;
  uint32_t value_size = DecodeFixed32(record + kVLogValueSizeOffset);

  uint64_t end =
      static_cast<uint64_t>(addr.offset) + kVLogHeaderSize + value_size;

  if (end > pool->write_offset || end > pool->mapped_len) {
    return Status::Corruption("bad HPDK VLog record during invalidate");
  }

  if (!IsRecordValid(pool, addr.offset)) {
    // Idempotent: already invalidated.
    return Status::OK();
  }

  Status s = SetRecordValid(pool, addr.offset, false);
  if (!s.ok()) {
    return s;
  }

  if (pool->valid_items > 0) {
    pool->valid_items--;
  }

  return PersistPoolHeader(pool);
}

bool PMManager::IsRecordValid(Pool* pool, uint32_t offset) const {
  if (pool == nullptr ||
      offset < kPoolHeaderSize ||
      offset + kVLogHeaderSize > pool->write_offset) {
    return false;
  }

  const char* record = pool->base + offset;

  return static_cast<unsigned char>(
             record[kVLogValidOffset]) == kVLogRecordValid;
}

Status PMManager::SetRecordValid(Pool* pool, uint32_t offset, bool valid) {
  if (pool == nullptr ||
      offset < kPoolHeaderSize ||
      offset + kVLogHeaderSize > pool->write_offset) {
    return Status::Corruption("bad HPDK record offset");
  }

  char* record = pool->base + offset;

  record[kVLogValidOffset] =
      static_cast<char>(valid ? kVLogRecordValid : kVLogRecordInvalid);

  return Persist(pool, record + kVLogValidOffset, 1);
}

PMManager::Pool* PMManager::FindReusablePool() const {
  for (size_t i = 0; i < pools_.size(); i++) {
    Pool* pool = pools_[i];

    if (pool == nullptr) {
      continue;
    }

    if (pool->valid_items == 0 &&
        pool->write_offset > kPoolHeaderSize) {
      return pool;
    }
  }

  return nullptr;
}

Status PMManager::ReusePool(Pool* pool) {
  if (pool == nullptr) {
    return Status::InvalidArgument("reuse pool is null");
  }

  pool->write_offset = kPoolHeaderSize;
  pool->total_items = 0;
  pool->valid_items = 0;

  // We do not need to memset the whole pool. Data after write_offset is ignored.
  Status s = PersistPoolHeader(pool);
  if (!s.ok()) {
    return s;
  }

  current_ = pool;

  return Status::OK();
}

}  // namespace hpdk
}  // namespace leveldb