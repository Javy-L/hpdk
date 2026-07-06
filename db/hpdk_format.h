#ifndef STORAGE_LEVELDB_DB_HPDK_FORMAT_H_
#define STORAGE_LEVELDB_DB_HPDK_FORMAT_H_

#include <stdint.h>
#include <stddef.h>

#include <string>

#include "leveldb/slice.h"
#include "util/coding.h"

namespace leveldb {
namespace hpdk {

// -----------------------------
// HPDK basic format constants
// -----------------------------

// VLog record:
// +----------------+------------+--------------+----------------------+
// | value_size 4B  | valid 1B   | reserved 3B  | value_content        |
// +----------------+------------+--------------+----------------------+
static const size_t kVLogHeaderSize = 8;
static const size_t kVLogValueSizeOffset = 0;
static const size_t kVLogValidOffset = 4;
static const size_t kVLogReservedOffset = 5;

static const unsigned char kVLogRecordValid = 1;
static const unsigned char kVLogRecordInvalid = 0;

// Value address:
// +--------------------+----------------+
// | value_pool_num 2B  | offset 4B      |
// +--------------------+----------------+
static const size_t kValueAddrSize = 6;

// SSTable value format in our LevelDB reproduction:
// +--------------------+----------------+
// | value_pool_num 2B  | offset 4B      |
// +--------------------+----------------+
//
// That means the value stored in MemTable / WAL / SSTable is no longer
// the real user value, but a 6-byte address pointing to VLog.
static const size_t kSSTValueSize = kValueAddrSize;

// B+-tree leaf value format:
// +--------------------+----------------+----------------------+
// | value_pool_num 2B  | offset 4B      | sstable_num 2B       |
// +--------------------+----------------+----------------------+
static const size_t kBTreeAddrSize = 8;

static const uint16_t kInvalidPoolNum = 0xffff;
static const uint16_t kInvalidSSTableNum = 0xffff;

// -----------------------------
// 2-byte fixed encoding helpers
// -----------------------------

inline void EncodeFixed16(char* dst, uint16_t value) {
  dst[0] = static_cast<char>(value & 0xff);
  dst[1] = static_cast<char>((value >> 8) & 0xff);
}

inline uint16_t DecodeFixed16(const char* ptr) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(ptr);
  return static_cast<uint16_t>(p[0]) |
         static_cast<uint16_t>(p[1] << 8);
}

inline void PutFixed16(std::string* dst, uint16_t value) {
  char buf[2];
  EncodeFixed16(buf, value);
  dst->append(buf, sizeof(buf));
}

// -----------------------------
// VLog address: 6B
// -----------------------------

struct ValueAddr {
  uint16_t pool_num;
  uint32_t offset;

  ValueAddr() : pool_num(kInvalidPoolNum), offset(0) {}

  ValueAddr(uint16_t p, uint32_t o) : pool_num(p), offset(o) {}

  bool IsValid() const {
    return pool_num != kInvalidPoolNum;
  }

  bool operator==(const ValueAddr& other) const {
    return pool_num == other.pool_num && offset == other.offset;
  }

  bool operator!=(const ValueAddr& other) const {
    return !(*this == other);
  }
};

inline void EncodeValueAddrTo(std::string* dst, const ValueAddr& addr) {
  PutFixed16(dst, addr.pool_num);
  PutFixed32(dst, addr.offset);
}

inline bool DecodeValueAddrFrom(const Slice& input, ValueAddr* addr) {
  if (input.size() != kValueAddrSize) {
    return false;
  }

  addr->pool_num = DecodeFixed16(input.data());
  addr->offset = DecodeFixed32(input.data() + 2);
  return true;
}

inline std::string EncodeValueAddr(const ValueAddr& addr) {
  std::string result;
  result.reserve(kValueAddrSize);
  EncodeValueAddrTo(&result, addr);
  return result;
}

// -----------------------------
// SSTable value format
// -----------------------------
//
// In HPDK, SSTable does not store the real value.
// It stores only key -> ValueAddr.
//
// In our LevelDB reproduction, this 6B ValueAddr is encoded as the
// "value" field of LevelDB entries.

inline std::string EncodeSSTValue(const ValueAddr& addr) {
  return EncodeValueAddr(addr);
}

inline bool DecodeSSTValue(const Slice& input, ValueAddr* addr) {
  return DecodeValueAddrFrom(input, addr);
}


inline uint16_t SSTableNumFromFileNumber(uint64_t file_number) {
  uint64_t v = file_number % kInvalidSSTableNum;
  return static_cast<uint16_t>(v);
}

// -----------------------------
// B+-tree address: 8B
// -----------------------------

struct BTreeAddr {
  ValueAddr value_addr;
  uint16_t sstable_num;

  BTreeAddr() : value_addr(), sstable_num(kInvalidSSTableNum) {}

  BTreeAddr(const ValueAddr& vaddr, uint16_t stable)
      : value_addr(vaddr), sstable_num(stable) {}

  bool IsValid() const {
    return value_addr.IsValid() && sstable_num != kInvalidSSTableNum;
  }

  bool operator==(const BTreeAddr& other) const {
    return value_addr == other.value_addr &&
           sstable_num == other.sstable_num;
  }

  bool operator!=(const BTreeAddr& other) const {
    return !(*this == other);
  }

  bool IsDeletion() const {
  return !value_addr.IsValid() && sstable_num != kInvalidSSTableNum;
}
};

inline void EncodeBTreeAddrTo(std::string* dst, const BTreeAddr& addr) {
  EncodeValueAddrTo(dst, addr.value_addr);
  PutFixed16(dst, addr.sstable_num);
}

inline bool DecodeBTreeAddrFrom(const Slice& input, BTreeAddr* addr) {
  if (input.size() != kBTreeAddrSize) {
    return false;
  }

  ValueAddr vaddr;
  if (!DecodeValueAddrFrom(Slice(input.data(), kValueAddrSize), &vaddr)) {
    return false;
  }

  addr->value_addr = vaddr;
  addr->sstable_num = DecodeFixed16(input.data() + kValueAddrSize);
  return true;
}

inline std::string EncodeBTreeAddr(const BTreeAddr& addr) {
  std::string result;
  result.reserve(kBTreeAddrSize);
  EncodeBTreeAddrTo(&result, addr);
  return result;
}

// -----------------------------
// VLog record format
// -----------------------------
//
// Physical format:
// +----------------+----------------------+
// | value_size 4B  | value_content        |
// +----------------+----------------------+

inline std::string EncodeVLogRecord(const Slice& value) {
  std::string result;
  result.reserve(kVLogHeaderSize + value.size());

  PutFixed32(&result, static_cast<uint32_t>(value.size()));
  result.push_back(static_cast<char>(kVLogRecordValid));
  result.push_back(0);
  result.push_back(0);
  result.push_back(0);
  result.append(value.data(), value.size());

  return result;
}

inline bool DecodeVLogHeader(const Slice& header, uint32_t* value_size) {
  if (header.size() < kVLogHeaderSize) {
    return false;
  }

  *value_size = DecodeFixed32(header.data() + kVLogValueSizeOffset);
  return true;
}


inline bool IsVLogRecordValid(const Slice& header) {
  if (header.size() < kVLogHeaderSize) {
    return false;
  }

  return static_cast<unsigned char>(
             header.data()[kVLogValidOffset]) == kVLogRecordValid;
}

inline size_t VLogRecordSize(uint32_t value_size) {
  return kVLogHeaderSize + static_cast<size_t>(value_size);
}

}  // namespace hpdk
}  // namespace leveldb

#endif  // STORAGE_LEVELDB_DB_HPDK_FORMAT_H_