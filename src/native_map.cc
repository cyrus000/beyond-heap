#include <napi.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

struct BufferStorage {
  static constexpr uint8_t kWideLength = 0x80;
  static constexpr uint32_t kLargeLength = 0x00ffffff;

  explicit BufferStorage(size_t byte_length)
      : references(1),
        small_length(byte_length <= 127
                         ? static_cast<uint8_t>(byte_length)
                         : kWideLength) {}
  std::atomic<uint32_t> references;
  uint8_t small_length;
  char value[1];

  static BufferStorage* Create(const char* bytes, size_t byte_length) {
    const size_t data_offset = DataOffset(byte_length);
    if (byte_length > SIZE_MAX - data_offset) throw std::bad_alloc();
    const size_t allocation_size =
        std::max(sizeof(BufferStorage), data_offset + byte_length);
    void* allocation = ::operator new(allocation_size);
    auto* storage = new (allocation) BufferStorage(byte_length);
    if (byte_length > 127) {
      const uint32_t stored_length =
          byte_length >= kLargeLength ? kLargeLength
                                      : static_cast<uint32_t>(byte_length);
      char* encoded_length = reinterpret_cast<char*>(storage) + sizeof(uint32_t) + 1;
      encoded_length[0] = static_cast<char>(stored_length);
      encoded_length[1] = static_cast<char>(stored_length >> 8);
      encoded_length[2] = static_cast<char>(stored_length >> 16);
      if (byte_length >= kLargeLength) {
        std::memcpy(reinterpret_cast<char*>(storage) + sizeof(uint64_t),
                    &byte_length, sizeof(byte_length));
      }
    }
    if (byte_length != 0) {
      std::memcpy(storage->Data(), bytes, byte_length);
    }
    return storage;
  }

  char* Data() {
    return reinterpret_cast<char*>(this) + StoredDataOffset();
  }
  const char* Data() const {
    return reinterpret_cast<const char*>(this) + StoredDataOffset();
  }

  size_t Length() const {
    if (small_length != kWideLength) return small_length;
    const uint32_t wide_length = WideLength();
    if (wide_length != kLargeLength) return wide_length;
    size_t large_length;
    std::memcpy(&large_length,
                reinterpret_cast<const char*>(this) + sizeof(uint64_t),
                sizeof(large_length));
    return large_length;
  }

  void Retain() { references.fetch_add(1, std::memory_order_relaxed); }
  void Release() {
    if (references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      this->~BufferStorage();
      ::operator delete(this);
    }
  }

 private:
  static size_t DataOffset(size_t byte_length) {
    if (byte_length <= 127) return offsetof(BufferStorage, value);
    return byte_length >= kLargeLength ? sizeof(uint64_t) + sizeof(size_t)
                                       : sizeof(uint64_t);
  }

  size_t StoredDataOffset() const {
    if (small_length != kWideLength) return offsetof(BufferStorage, value);
    const uint32_t wide_length = WideLength();
    return wide_length == kLargeLength ? sizeof(uint64_t) + sizeof(size_t)
                                       : sizeof(uint64_t);
  }

  uint32_t WideLength() const {
    const char* encoded_length =
        reinterpret_cast<const char*>(this) + sizeof(uint32_t) + 1;
    return static_cast<uint32_t>(static_cast<unsigned char>(encoded_length[0])) |
           (static_cast<uint32_t>(
                static_cast<unsigned char>(encoded_length[1]))
            << 8) |
           (static_cast<uint32_t>(
                static_cast<unsigned char>(encoded_length[2]))
            << 16);
  }
};

static_assert(offsetof(BufferStorage, value) == sizeof(uint32_t) + sizeof(uint8_t));

struct TinyBufferPage {
  std::atomic<uint32_t> references;
  size_t next_slot;
};

class TinyBufferArena {
 public:
  static constexpr size_t kPageShift = 16;
  static constexpr size_t kPageSize = size_t{1} << kPageShift;

  TinyBufferArena() = default;
  TinyBufferArena(const TinyBufferArena&) = delete;
  TinyBufferArena& operator=(const TinyBufferArena&) = delete;
  ~TinyBufferArena() { ReleasePages(); }

  char* Allocate(const char* byte) {
    TinyBufferPage* page = CurrentPage();
    if (page->next_slot == SlotCount()) {
      page = ReusablePage();
      if (page == nullptr) page = NewPage();
      current_ = page;
    }
    const size_t slot = page->next_slot++;
    char* data = reinterpret_cast<char*>(page) + DataOffset() + slot * 2 + 1;
    page->references.fetch_add(1, std::memory_order_relaxed);
    *data = *byte;
    return data;
  }

  static TinyBufferPage* PageFor(const void* data) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(data);
    return reinterpret_cast<TinyBufferPage*>(
        address & ~(static_cast<uintptr_t>(kPageSize) - 1));
  }

  static void Retain(const void* data) {
    PageFor(data)->references.fetch_add(1, std::memory_order_relaxed);
  }

  static void Release(const void* data) {
    TinyBufferPage* page = PageFor(data);
    if (page->references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      page->~TinyBufferPage();
      ::operator delete(page, std::align_val_t(kPageSize));
    }
  }

  void ReleasePages() noexcept {
    for (TinyBufferPage* page : pages_) {
      if (page->references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        page->~TinyBufferPage();
        ::operator delete(page, std::align_val_t(kPageSize));
      }
    }
    pages_.clear();
    current_ = nullptr;
  }

 private:
  static constexpr size_t DataOffset() {
    return (sizeof(TinyBufferPage) + 7) & ~size_t{7};
  }
  static constexpr size_t SlotCount() {
    return (kPageSize - DataOffset() - 2) / 2 + 1;
  }

  TinyBufferPage* CurrentPage() {
    if (current_ != nullptr && current_->next_slot < SlotCount()) {
      return current_;
    }
    TinyBufferPage* page = ReusablePage();
    if (page == nullptr) page = NewPage();
    current_ = page;
    return page;
  }

  TinyBufferPage* ReusablePage() {
    for (TinyBufferPage* page : pages_) {
      if (page->references.load(std::memory_order_acquire) == 1) {
        page->next_slot = 0;
        return page;
      }
    }
    return nullptr;
  }

  TinyBufferPage* NewPage() {
    void* allocation = ::operator new(kPageSize, std::align_val_t(kPageSize));
    auto* page = new (allocation) TinyBufferPage();
    page->references.store(1, std::memory_order_relaxed);
    page->next_slot = 0;
    try {
      pages_.push_back(page);
    } catch (...) {
      page->~TinyBufferPage();
      ::operator delete(page, std::align_val_t(kPageSize));
      throw;
    }
    return page;
  }

  std::vector<TinyBufferPage*> pages_;
  TinyBufferPage* current_ = nullptr;
};

struct BufferArenaPage {
  std::atomic<uint32_t> references;
  size_t next_offset;
  class BufferStorageArena* owner;
  bool reusable;
};

class BufferStorageArena {
 public:
  static constexpr size_t kPageShift = 16;
  static constexpr size_t kPageSize = size_t{1} << kPageShift;

  BufferStorageArena() = default;
  BufferStorageArena(const BufferStorageArena&) = delete;
  BufferStorageArena& operator=(const BufferStorageArena&) = delete;
  ~BufferStorageArena() { ReleasePages(); }

  BufferStorage* Allocate(const char* bytes, size_t length) {
    const size_t object_size = Align(std::max(
        sizeof(BufferStorage), offsetof(BufferStorage, value) + length));
    if (object_size > kPageSize - DataOffset()) return nullptr;
    BufferArenaPage* page = CurrentPage(object_size);
    if (page == nullptr) {
      page = nullptr;
      if (!reusable_pages_.empty()) {
        page = reusable_pages_.back();
        reusable_pages_.pop_back();
        page->reusable = false;
      }
      if (page == nullptr) page = NewPage();
      current_ = page;
    }
    auto* storage = reinterpret_cast<BufferStorage*>(
        reinterpret_cast<char*>(page) + DataOffset() + page->next_offset);
    page->next_offset += object_size;
    new (storage) BufferStorage(length);
    if (length != 0) std::memcpy(storage->Data(), bytes, length);
    page->references.fetch_add(1, std::memory_order_relaxed);
    return storage;
  }

  static void Release(BufferStorage* storage) {
    if (storage->references.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    auto* page = PageFor(storage);
    storage->~BufferStorage();
    const uint32_t page_references =
        page->references.fetch_sub(1, std::memory_order_acq_rel);
    if (page_references == 1) {
      page->~BufferArenaPage();
      ::operator delete(page, std::align_val_t(kPageSize));
    } else if (page_references == 2 && page->owner != nullptr) {
      page->owner->MarkReusable(page);
    }
  }

  void Reset() noexcept {
    reusable_pages_.clear();
    for (BufferArenaPage* page : pages_) {
      page->reusable = false;
      if (page->references.load(std::memory_order_acquire) == 1) {
        page->next_offset = 0;
        page->reusable = true;
        reusable_pages_.push_back(page);
      }
    }
    current_ = nullptr;
  }

  void ReleasePages() noexcept {
    for (BufferArenaPage* page : pages_) {
      page->owner = nullptr;
      page->reusable = false;
      if (page->references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        page->~BufferArenaPage();
        ::operator delete(page, std::align_val_t(kPageSize));
      }
    }
    pages_.clear();
    reusable_pages_.clear();
    current_ = nullptr;
  }

 private:
  void MarkReusable(BufferArenaPage* page) {
    if (page->owner != this || page->reusable) return;
    page->next_offset = 0;
    page->reusable = true;
    if (current_ != page) reusable_pages_.push_back(page);
  }

  static constexpr size_t Align(size_t value) {
    return (value + 7) & ~size_t{7};
  }
  static constexpr size_t DataOffset() { return Align(sizeof(BufferArenaPage)); }

  static BufferArenaPage* PageFor(const void* storage) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(storage);
    return reinterpret_cast<BufferArenaPage*>(
        address & ~(static_cast<uintptr_t>(kPageSize) - 1));
  }

  BufferArenaPage* CurrentPage(size_t required) {
    if (current_ != nullptr &&
        current_->references.load(std::memory_order_acquire) == 1) {
      current_->next_offset = 0;
    }
    if (current_ != nullptr &&
        required <= kPageSize - DataOffset() - current_->next_offset) {
      return current_;
    }
    return nullptr;
  }

  BufferArenaPage* NewPage() {
    reusable_pages_.reserve(pages_.size() + 1);
    void* allocation = ::operator new(kPageSize, std::align_val_t(kPageSize));
    auto* page = new (allocation) BufferArenaPage();
    page->references.store(1, std::memory_order_relaxed);
    page->next_offset = 0;
    page->owner = this;
    page->reusable = false;
    try {
      pages_.push_back(page);
    } catch (...) {
      page->~BufferArenaPage();
      ::operator delete(page, std::align_val_t(kPageSize));
      throw;
    }
    return page;
  }

  std::vector<BufferArenaPage*> pages_;
  std::vector<BufferArenaPage*> reusable_pages_;
  BufferArenaPage* current_ = nullptr;
};

struct Entry {
  static constexpr uintptr_t kTinyBufferTag = 1;
  static constexpr uintptr_t kBufferTag = 2;
  static constexpr uintptr_t kAsciiTag = 4;
  static constexpr uintptr_t kArenaBufferTag = 6;
  static constexpr uintptr_t kTagMask = 7;

  Entry() = default;
  Entry(const Entry&) = delete;
  Entry& operator=(const Entry&) = delete;
  Entry(Entry&& other) noexcept
      : tagged_value(std::exchange(other.tagged_value, 0)) {}
  Entry& operator=(Entry&& other) noexcept {
    if (this == &other) return *this;
    Destroy();
    tagged_value = std::exchange(other.tagged_value, 0);
    return *this;
  }
  ~Entry() { Destroy(); }

  void Destroy() {
    if (tagged_value == 0) return;
    if (IsTinyBuffer()) TinyBufferArena::Release(TinyData());
    else if (IsArenaBuffer()) BufferStorageArena::Release(Buffer());
    else if (IsBuffer()) Buffer()->Release();
    else delete String();
    tagged_value = 0;
  }

  void SetString(std::string_view text, bool ascii) {
    std::string* replacement = new std::string(text);
    Destroy();
    tagged_value = reinterpret_cast<uintptr_t>(replacement) |
                   (ascii ? kAsciiTag : 0);
  }

  void SetBuffer(const char* bytes, size_t length) {
    SetBuffer(bytes, length, nullptr, nullptr);
  }

  void SetBuffer(const char* bytes, size_t length, TinyBufferArena* tiny_arena,
                 BufferStorageArena* value_arena) {
    if (length == 1 && tiny_arena != nullptr) {
      char* data = tiny_arena->Allocate(bytes);
      Destroy();
      tagged_value = reinterpret_cast<uintptr_t>(data);
      return;
    }
    if (length > 1 && length <= 127 && value_arena != nullptr) {
      BufferStorage* replacement = value_arena->Allocate(bytes, length);
      if (replacement != nullptr) {
        Destroy();
        tagged_value =
            reinterpret_cast<uintptr_t>(replacement) | kArenaBufferTag;
        return;
      }
    }
    BufferStorage* replacement = BufferStorage::Create(bytes, length);
    Destroy();
    tagged_value = reinterpret_cast<uintptr_t>(replacement) | kBufferTag;
  }

  bool IsTinyBuffer() const {
    return (tagged_value & kTinyBufferTag) != 0;
  }
  bool IsBuffer() const {
    const uintptr_t tag = tagged_value & kTagMask;
    return IsTinyBuffer() || tag == kBufferTag || tag == kArenaBufferTag;
  }
  bool IsArenaBuffer() const {
    return (tagged_value & kTagMask) == kArenaBufferTag;
  }
  bool IsAscii() const { return (tagged_value & kAsciiTag) != 0; }
  BufferStorage* Buffer() const {
    return reinterpret_cast<BufferStorage*>(tagged_value & ~kTagMask);
  }
  const char* TinyData() const {
    return reinterpret_cast<const char*>(tagged_value);
  }
  const char* BufferData() const {
    return IsTinyBuffer() ? TinyData() : Buffer()->Data();
  }
  size_t BufferLength() const {
    return IsTinyBuffer() ? 1 : Buffer()->Length();
  }
  void RetainBuffer() const {
    if (IsTinyBuffer()) TinyBufferArena::Retain(TinyData());
    else Buffer()->Retain();
  }
  void ReleaseBuffer() const {
    if (IsTinyBuffer()) TinyBufferArena::Release(TinyData());
    else if (IsArenaBuffer()) BufferStorageArena::Release(Buffer());
    else Buffer()->Release();
  }
  void* BufferHint() const {
    if (IsTinyBuffer()) return const_cast<char*>(TinyData());
    if (IsArenaBuffer()) {
      return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(Buffer()) |
                                     kArenaBufferTag);
    }
    return Buffer();
  }
  std::string* String() const {
    return reinterpret_cast<std::string*>(tagged_value & ~kTagMask);
  }

 private:
  uintptr_t tagged_value = 0;
};

static_assert(sizeof(Entry) == 8);

static size_t HashKey(std::string_view key) {
  if (key.size() < 16) {
    uint32_t hash = 5381;
    for (unsigned char byte : key) hash = ((hash << 5) + hash) ^ byte;
    hash ^= hash >> 16;
    hash *= 0x7feb352dU;
    hash ^= hash >> 15;
    hash *= 0x846ca68bU;
    hash ^= hash >> 16;
    return hash;
  }
  return std::hash<std::string_view>{}(key);
}

struct KeyArenaPage {
  std::atomic<uint32_t> references;
  size_t next_offset;
};

class KeyArena {
 public:
  static constexpr size_t kPageShift = 16;
  static constexpr size_t kPageSize = size_t{1} << kPageShift;

  KeyArena() = default;
  KeyArena(const KeyArena&) = delete;
  KeyArena& operator=(const KeyArena&) = delete;
  ~KeyArena() { ReleasePages(); }

  char* Store(std::string_view key) {
    if (key.size() > SIZE_MAX - sizeof(size_t) - 7) return nullptr;
    const size_t record_size = Align(sizeof(size_t) + key.size());
    if (record_size > kPageSize - DataOffset()) return nullptr;
    KeyArenaPage* page = CurrentPage(record_size);
    if (page == nullptr) {
      page = ReusablePage(record_size);
      if (page == nullptr) page = NewPage();
      current_ = page;
    }
    char* record = reinterpret_cast<char*>(page) + DataOffset() +
                   page->next_offset;
    page->next_offset += record_size;
    page->references.fetch_add(1, std::memory_order_relaxed);
    const size_t length = key.size();
    std::memcpy(record, &length, sizeof(length));
    if (!key.empty()) std::memcpy(record + sizeof(length), key.data(), key.size());
    return record;
  }

  static std::string_view View(const char* record) {
    size_t length;
    std::memcpy(&length, record, sizeof(length));
    return std::string_view(record + sizeof(length), length);
  }

  static void Release(const void* record) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(record);
    auto* page = reinterpret_cast<KeyArenaPage*>(
        address & ~(static_cast<uintptr_t>(kPageSize) - 1));
    if (page->references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      page->~KeyArenaPage();
      ::operator delete(page, std::align_val_t(kPageSize));
    }
  }

  void Reset() noexcept {
    for (KeyArenaPage* page : pages_) {
      if (page->references.load(std::memory_order_acquire) == 1) {
        page->next_offset = 0;
      }
    }
    current_ = nullptr;
  }

  void ReleasePages() noexcept {
    for (KeyArenaPage* page : pages_) {
      if (page->references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        page->~KeyArenaPage();
        ::operator delete(page, std::align_val_t(kPageSize));
      }
    }
    pages_.clear();
    current_ = nullptr;
  }

 private:
  static constexpr size_t Align(size_t value) {
    return (value + 7) & ~size_t{7};
  }
  static constexpr size_t DataOffset() {
    return Align(sizeof(KeyArenaPage));
  }

  KeyArenaPage* CurrentPage(size_t required) {
    if (current_ != nullptr &&
        current_->references.load(std::memory_order_acquire) == 1) {
      current_->next_offset = 0;
    }
    if (current_ != nullptr &&
        required <= kPageSize - DataOffset() - current_->next_offset) {
      return current_;
    }
    return nullptr;
  }

  KeyArenaPage* ReusablePage(size_t required) {
    for (KeyArenaPage* page : pages_) {
      if (page->references.load(std::memory_order_acquire) == 1) {
        page->next_offset = 0;
        if (required <= kPageSize - DataOffset()) return page;
      }
    }
    return nullptr;
  }

  KeyArenaPage* NewPage() {
    void* allocation = ::operator new(kPageSize, std::align_val_t(kPageSize));
    auto* page = new (allocation) KeyArenaPage();
    page->references.store(1, std::memory_order_relaxed);
    page->next_offset = 0;
    try {
      pages_.push_back(page);
    } catch (...) {
      page->~KeyArenaPage();
      ::operator delete(page, std::align_val_t(kPageSize));
      throw;
    }
    return page;
  }

  std::vector<KeyArenaPage*> pages_;
  KeyArenaPage* current_ = nullptr;
};

class CompactKey {
 public:
  CompactKey() = default;
  CompactKey(const CompactKey&) = delete;
  CompactKey& operator=(const CompactKey&) = delete;

  CompactKey(CompactKey&& other) noexcept { MoveFrom(other); }
  CompactKey& operator=(CompactKey&& other) noexcept {
    if (this != &other) {
      Destroy();
      MoveFrom(other);
    }
    return *this;
  }

  ~CompactKey() { Destroy(); }

  void assign(std::string_view key, KeyArena* arena) {
    CompactKey replacement;
    if (!Encode(key, replacement.value_)) {
      char* record = arena->Store(key);
      if (record != nullptr) {
        replacement.value_ = reinterpret_cast<uintptr_t>(record) | kArenaTag;
      } else {
        auto* owned = new std::string(key);
        replacement.value_ = reinterpret_cast<uintptr_t>(owned);
      }
    }
    Destroy();
    MoveFrom(replacement);
  }

  static bool Encode(std::string_view key, uint64_t& encoded) {
    if (key.size() <= kAsciiCapacity) {
      uint64_t word = kPackedTag |
                      (static_cast<uint64_t>(key.size()) << kAsciiLengthShift);
      for (size_t i = 0; i < key.size(); ++i) {
        const unsigned char byte = static_cast<unsigned char>(key[i]);
        if (byte > 0x7f) return false;
        word |= static_cast<uint64_t>(byte) << (kPackedShift + i * 7);
      }
      encoded = word;
      return true;
    }
    if (key.size() <= kBase36Capacity) {
      uint64_t word = kPackedTag | kBase36Mode |
                      (static_cast<uint64_t>(key.size()) << kBase36LengthShift);
      for (size_t i = 0; i < key.size(); ++i) {
        const unsigned char byte = static_cast<unsigned char>(key[i]);
        uint8_t code;
        if (byte >= '0' && byte <= '9') {
          code = static_cast<uint8_t>(byte - '0');
        } else if (byte >= 'a' && byte <= 'z') {
          code = static_cast<uint8_t>(byte - 'a' + 10);
        } else {
          return false;
        }
        word |= static_cast<uint64_t>(code) << (kPackedShift + i * 6);
      }
      encoded = word;
      return true;
    }
    return false;
  }

  bool Matches(std::string_view key, uint64_t packed_key,
               bool is_packable) const {
    if (IsPacked()) return is_packable && value_ == packed_key;
    return FallbackView() == key;
  }

  bool operator==(const CompactKey& other) const {
    if (IsPacked() || other.IsPacked()) {
      return IsPacked() && other.IsPacked() && value_ == other.value_;
    }
    return FallbackView() == other.FallbackView();
  }

  size_t size() const {
    if (!IsPacked()) return FallbackView().size();
    return (value_ & kBase36Mode)
               ? (value_ >> kBase36LengthShift) & 0xf
               : (value_ >> kAsciiLengthShift) & 0xf;
  }

  size_t Hash() const {
    if (!IsPacked()) return HashKey(FallbackView());
    char decoded[kBase36Capacity];
    const size_t length = Decode(decoded);
    return HashKey(std::string_view(decoded, length));
  }

 private:
  static constexpr uint64_t kPackedTag = 1;
  static constexpr uint64_t kArenaTag = 2;
  static constexpr uint64_t kBase36Mode = 2;
  static constexpr size_t kPackedShift = 2;
  static constexpr size_t kAsciiCapacity = 8;
  static constexpr size_t kBase36Capacity = 9;
  static constexpr size_t kAsciiLengthShift = 58;
  static constexpr size_t kBase36LengthShift = 56;

  bool IsPacked() const { return (value_ & kPackedTag) != 0; }
  bool IsArenaKey() const { return (value_ & 3) == kArenaTag; }

  std::string* HeapKey() const {
    return reinterpret_cast<std::string*>(value_ & ~uint64_t{3});
  }

  std::string_view FallbackView() const {
    if (IsArenaKey()) {
      return KeyArena::View(
          reinterpret_cast<const char*>(value_ & ~uint64_t{3}));
    }
    return *HeapKey();
  }

  size_t Decode(char* output) const {
    if ((value_ & kBase36Mode) == 0) {
      const size_t length = (value_ >> kAsciiLengthShift) & 0xf;
      for (size_t i = 0; i < length; ++i) {
        output[i] = static_cast<char>((value_ >> (kPackedShift + i * 7)) & 0x7f);
      }
      return length;
    }
    const size_t length = (value_ >> kBase36LengthShift) & 0xf;
    for (size_t i = 0; i < length; ++i) {
      const uint8_t code =
          static_cast<uint8_t>((value_ >> (kPackedShift + i * 6)) & 0x3f);
      output[i] = static_cast<char>(code < 10 ? '0' + code : 'a' + code - 10);
    }
    return length;
  }

  void Destroy() {
    if (value_ != 0 && !IsPacked()) {
      if (IsArenaKey()) KeyArena::Release(
          reinterpret_cast<const void*>(value_ & ~uint64_t{3}));
      else delete HeapKey();
    }
    value_ = 0;
  }

  void MoveFrom(CompactKey& other) {
    value_ = std::exchange(other.value_, 0);
  }

  uint64_t value_ = 0;
};

static_assert(sizeof(CompactKey) == 8);

struct Slot {
  CompactKey key;
  Entry entry;
};

static_assert(sizeof(Slot) == 16);

class DenseSlots {
  static constexpr size_t kPageShift = 12;
  static constexpr size_t kPageSize = size_t{1} << kPageShift;
  static constexpr size_t kPageMask = kPageSize - 1;

 public:
  DenseSlots() = default;
  DenseSlots(const DenseSlots&) = delete;
  DenseSlots& operator=(const DenseSlots&) = delete;
  ~DenseSlots() { Release(); }

  size_t size() const { return size_; }
  Slot& operator[](size_t index) { return pages_[index >> kPageShift][index & kPageMask]; }
  const Slot& operator[](size_t index) const {
    return pages_[index >> kPageShift][index & kPageMask];
  }

  void Reserve(size_t requested) {
    pages_.reserve((requested + kPageMask) >> kPageShift);
  }

  void Push(Slot&& slot) {
    const size_t page_index = size_ >> kPageShift;
    if (page_index == pages_.size()) {
      Slot* page = std::allocator<Slot>{}.allocate(kPageSize);
      try {
        pages_.push_back(page);
      } catch (...) {
        std::allocator<Slot>{}.deallocate(page, kPageSize);
        throw;
      }
    }
    new (pages_[page_index] + (size_ & kPageMask)) Slot(std::move(slot));
    ++size_;
  }

  void Pop() {
    --size_;
    (*this)[size_].~Slot();
    if ((size_ & kPageMask) == 0) {
      std::allocator<Slot>{}.deallocate(pages_.back(), kPageSize);
      pages_.pop_back();
    }
  }

  void Clear() noexcept {
    while (size_ != 0) {
      --size_;
      (*this)[size_].~Slot();
    }
  }

  void Release() noexcept {
    Clear();
    for (Slot* page : pages_) {
      std::allocator<Slot>{}.deallocate(page, kPageSize);
    }
    std::vector<Slot*>().swap(pages_);
  }

 private:
  std::vector<Slot*> pages_;
  size_t size_ = 0;
};

class BeyondMap : public Napi::ObjectWrap<BeyondMap> {
 public:
  static Napi::Object Init(Napi::Env env, Napi::Object exports) {
    Napi::Function ctor = DefineClass(
        env, "BeyondMap",
        {
            InstanceMethod("set", &BeyondMap::Set,
                           static_cast<napi_property_attributes>(
                               napi_writable | napi_configurable)),
            InstanceMethod("setMany", &BeyondMap::SetMany),
            InstanceMethod("setManyPacked", &BeyondMap::SetManyPacked),
            InstanceMethod("get", &BeyondMap::Get,
                           static_cast<napi_property_attributes>(
                               napi_writable | napi_configurable)),
            InstanceMethod("getCopy", &BeyondMap::GetCopy),
            InstanceMethod("getMany", &BeyondMap::GetMany),
            InstanceMethod("getManyPacked", &BeyondMap::GetManyPacked),
            InstanceMethod("has", &BeyondMap::Has),
            InstanceMethod("hasManyPacked", &BeyondMap::HasManyPacked),
            InstanceMethod("delete", &BeyondMap::Delete),
            InstanceMethod("clear", &BeyondMap::Clear),
            InstanceMethod("memoryUsage", &BeyondMap::MemoryUsage),
            InstanceMethod("close", &BeyondMap::Close),
            InstanceAccessor("size", &BeyondMap::Size, nullptr),
        });
    napi_value prototype;
    napi_value fast_set;
    napi_value fast_get;
    napi_value fast_get_copy;
    if (napi_get_named_property(env, ctor, "prototype", &prototype) != napi_ok ||
        napi_create_function(env, "set", NAPI_AUTO_LENGTH, &BeyondMap::FastSet,
                             nullptr, &fast_set) != napi_ok ||
        napi_set_named_property(env, prototype, "set", fast_set) != napi_ok ||
        napi_create_function(env, "get", NAPI_AUTO_LENGTH, &BeyondMap::FastGet,
                             nullptr, &fast_get) != napi_ok ||
        napi_set_named_property(env, prototype, "get", fast_get) != napi_ok ||
        napi_create_function(env, "getCopy", NAPI_AUTO_LENGTH,
                             &BeyondMap::FastGetCopy, nullptr,
                             &fast_get_copy) != napi_ok ||
        napi_set_named_property(env, prototype, "getCopy", fast_get_copy) !=
            napi_ok) {
      Napi::Error::New(env, "failed to install native map methods")
          .ThrowAsJavaScriptException();
      return exports;
    }
    exports.Set("BeyondMap", ctor);
    return exports;
  }

  explicit BeyondMap(const Napi::CallbackInfo& info)
      : Napi::ObjectWrap<BeyondMap>(info), closed_(false) {}
  ~BeyondMap() override { ReleaseSlots(); }

 private:
  static constexpr size_t kInitialCapacity = 16;
  static constexpr size_t kMaxLoadPercent = 70;
  static constexpr size_t kNotFound = static_cast<size_t>(-1);
  static constexpr uint32_t kDeletedBucket = UINT32_MAX;
  static constexpr unsigned kDenseIndexBits = 26;
  static constexpr uint32_t kDenseIndexMask =
      (static_cast<uint32_t>(1) << kDenseIndexBits) - 1;
  static constexpr uint32_t kDenseTagMask =
      (static_cast<uint32_t>(1) << (32 - kDenseIndexBits)) - 1;
  TinyBufferArena tiny_buffers_;
  BufferStorageArena buffer_storage_;
  KeyArena key_arena_;
  DenseSlots slots_;
  std::vector<uint32_t> buckets_;
  size_t capacity_ = 0;
  std::vector<uint32_t> packed_buckets_;
  std::vector<uint8_t> packed_records_;
  std::vector<uint32_t> packed_record_buckets_;
  size_t packed_key_width_ = 0;
  size_t packed_value_width_ = 0;
  size_t size_ = 0;
  size_t tombstones_ = 0;
  bool packed_mode_ = false;
  bool closed_;

  static napi_value FastSet(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_value receiver;
    if (napi_get_cb_info(env, info, &argc, argv, &receiver, nullptr) != napi_ok) {
      return nullptr;
    }
    void* wrapped = nullptr;
    if (napi_unwrap(env, receiver, &wrapped) != napi_ok || wrapped == nullptr) {
      napi_throw_error(env, nullptr, "invalid BeyondMap receiver");
      return nullptr;
    }
    auto* map = static_cast<BeyondMap*>(wrapped);
    if (map->closed_) {
      napi_throw_error(env, nullptr, "BeyondMap is closed");
      return nullptr;
    }
    if (map->packed_mode_) {
      napi_throw_type_error(
          env, nullptr,
          "packed-mode maps accept packed records only; use clear() to reset");
      return nullptr;
    }
    if (argc != 2) {
      napi_throw_type_error(
          env, nullptr, "set expects a string key and string or byte value");
      return nullptr;
    }

    Napi::Env napi_env(env);
    std::array<char, 256> key_storage;
    std::string overflow_key;
    std::string_view key;
    if (!ReadUtf8(napi_env, Napi::Value(env, argv[0]), key_storage,
                  overflow_key, key)) {
      napi_throw_type_error(
          env, nullptr, "set expects a string key and string or byte value");
      return nullptr;
    }

    Entry entry;
    std::array<char, 256> value_storage;
    std::string overflow_value;
    std::string_view value;
    bool ascii = false;
    if (ReadUtf8(napi_env, Napi::Value(env, argv[1]), value_storage,
                 overflow_value, value, &ascii)) {
      entry.SetString(value, ascii);
    } else {
      bool is_buffer = false;
      if (napi_is_buffer(env, argv[1], &is_buffer) != napi_ok) return nullptr;
      if (is_buffer) {
        void* bytes = nullptr;
        size_t length = 0;
        if (napi_get_buffer_info(env, argv[1], &bytes, &length) != napi_ok) {
          napi_throw_error(env, nullptr, "failed to read Buffer value");
          return nullptr;
        }
        entry.SetBuffer(static_cast<const char*>(bytes), length,
                        &map->tiny_buffers_, &map->buffer_storage_);
      } else {
        bool is_typed_array = false;
        if (napi_is_typedarray(env, argv[1], &is_typed_array) != napi_ok ||
            !is_typed_array) {
          napi_throw_type_error(
              env, nullptr, "value must be a string, Buffer, or Uint8Array");
          return nullptr;
        }
        napi_typedarray_type array_type;
        size_t length = 0;
        void* bytes = nullptr;
        if (napi_get_typedarray_info(env, argv[1], &array_type, &length,
                                     &bytes, nullptr, nullptr) != napi_ok) {
          napi_throw_type_error(
              env, nullptr, "value must be a string, Buffer, or Uint8Array");
          return nullptr;
        }
        if (array_type != napi_uint8_array &&
            array_type != napi_uint8_clamped_array) {
          napi_throw_type_error(
              env, nullptr, "value must be a string, Buffer, or Uint8Array");
          return nullptr;
        }
        entry.SetBuffer(static_cast<const char*>(bytes), length,
                        &map->tiny_buffers_, &map->buffer_storage_);
      }
    }
    map->SetEntry(key, std::move(entry));
    return receiver;
  }

  static napi_value FastGet(napi_env env, napi_callback_info info) {
    return FastGetImpl(env, info, false);
  }

  static napi_value FastGetCopy(napi_env env, napi_callback_info info) {
    return FastGetImpl(env, info, true);
  }

  static napi_value FastGetImpl(napi_env env, napi_callback_info info,
                                bool copy_buffer) {
    size_t argc = 2;
    napi_value argv[2];
    napi_value receiver;
    if (napi_get_cb_info(env, info, &argc, argv, &receiver, nullptr) != napi_ok) {
      return nullptr;
    }
    void* wrapped = nullptr;
    if (napi_unwrap(env, receiver, &wrapped) != napi_ok || wrapped == nullptr) {
      napi_throw_error(env, nullptr, "invalid BeyondMap receiver");
      return nullptr;
    }
    auto* map = static_cast<BeyondMap*>(wrapped);
    if (map->closed_) {
      napi_throw_error(env, nullptr, "BeyondMap is closed");
      return nullptr;
    }
    if (argc != 1) {
      napi_throw_type_error(env, nullptr, "get expects a string key");
      return nullptr;
    }
    Napi::Env napi_env(env);
    std::array<char, 256> key_storage;
    std::string overflow_key;
    std::string_view key;
    if (!ReadUtf8(napi_env, Napi::Value(env, argv[0]), key_storage,
                  overflow_key, key)) {
      napi_throw_type_error(env, nullptr, "get expects a string key");
      return nullptr;
    }
    if (map->packed_mode_) {
      const size_t record = map->FindPacked(key);
      if (record == kNotFound) {
        napi_value result;
        napi_get_undefined(env, &result);
        return result;
      }
      const size_t offset = record * map->PackedRecordWidth() +
                            map->packed_key_width_;
      napi_value result;
      const napi_status status = napi_create_buffer_copy(
          env, map->packed_value_width_,
          map->packed_records_.data() + offset, nullptr, &result);
      return status == napi_ok ? result : nullptr;
    }
    const size_t index = map->Find(key);
    if (index == kNotFound) {
      napi_value result;
      napi_get_undefined(env, &result);
      return result;
    }
    Entry& entry = map->slots_[index].entry;
    if (copy_buffer && entry.IsBuffer()) {
      napi_value result;
      const napi_status status = napi_create_buffer_copy(
          env, entry.BufferLength(), entry.BufferData(), nullptr, &result);
      return status == napi_ok ? result : nullptr;
    }
    return ToJsValue(napi_env, entry);
  }

  static size_t Hash(std::string_view key) {
    return HashKey(key);
  }

  static uint8_t ControlTag(size_t hash) {
    uint32_t folded = static_cast<uint32_t>(hash);
    if constexpr (sizeof(size_t) > sizeof(uint32_t)) {
      folded ^= static_cast<uint32_t>(hash >> 32);
    }
    folded ^= folded >> 16;
    return static_cast<uint8_t>((folded >> 25) & kDenseTagMask);
  }

  static uint32_t EncodeDenseBucket(size_t slot_index, size_t hash) {
    const uint32_t dense_id = static_cast<uint32_t>(slot_index + 1);
    if (dense_id >= kDenseIndexMask) throw std::bad_alloc();
    return (dense_id << (32 - kDenseIndexBits)) |
           (ControlTag(hash) & kDenseTagMask);
  }

  static size_t DecodeDenseIndex(uint32_t bucket) {
    return (bucket >> (32 - kDenseIndexBits)) - 1;
  }

  static bool ReadUtf8(Napi::Env env, Napi::Value value,
                       std::array<char, 256>& inline_storage,
                       std::string& overflow_storage, std::string_view& text,
                       bool* is_ascii = nullptr) {
    size_t capacity = 0;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &capacity) != napi_ok) {
      return false;
    }
    overflow_storage.clear();
    const bool use_inline = capacity < inline_storage.size();
    char* encoded = inline_storage.data();
    size_t encoded_capacity = inline_storage.size();
    if (!use_inline) {
      if (capacity == SIZE_MAX) return false;
      overflow_storage.resize(capacity + 1);
      encoded = overflow_storage.data();
      encoded_capacity = overflow_storage.size();
    }
    size_t written = 0;
    if (napi_get_value_string_utf8(env, value, encoded, encoded_capacity,
                                   &written) != napi_ok) {
      return false;
    }
    bool ascii = true;
    bool contains_replacement = false;
    for (size_t i = 0; i < written; ++i) {
      const uint8_t byte = static_cast<uint8_t>(encoded[i]);
      if (byte >= 0x80) ascii = false;
      if (byte == 0xef && i + 2 < written &&
          static_cast<uint8_t>(encoded[i + 1]) == 0xbf &&
          static_cast<uint8_t>(encoded[i + 2]) == 0xbd) {
        contains_replacement = true;
      }
    }
    if (!contains_replacement) {
      text = std::string_view(encoded, written);
      if (is_ascii != nullptr) *is_ascii = ascii;
      return true;
    }

    size_t utf16_length = 0;
    if (napi_get_value_string_utf16(env, value, nullptr, 0, &utf16_length) !=
        napi_ok) {
      return false;
    }
    std::array<char16_t, 256> utf16_inline{};
    std::u16string utf16_overflow;
    char16_t* utf16_data = nullptr;
    size_t utf16_capacity = 0;
    if (utf16_length < utf16_inline.size()) {
      utf16_data = utf16_inline.data();
      utf16_capacity = utf16_inline.size();
    } else {
      if (utf16_length == SIZE_MAX) return false;
      utf16_overflow.resize(utf16_length + 1);
      utf16_data = utf16_overflow.data();
      utf16_capacity = utf16_overflow.size();
    }
    size_t utf16_written = 0;
    if (napi_get_value_string_utf16(
            env, value, utf16_data, utf16_capacity, &utf16_written) != napi_ok) {
      return false;
    }
    const char16_t* utf16 = utf16_data;
    bool has_lone_surrogate = false;
    for (size_t i = 0; i < utf16_written; ++i) {
      const uint32_t code_unit = utf16[i];
      if (code_unit >= 0xd800 && code_unit <= 0xdbff) {
        if (i + 1 < utf16_written && utf16[i + 1] >= 0xdc00 &&
            utf16[i + 1] <= 0xdfff) {
          ++i;
        } else {
          has_lone_surrogate = true;
        }
      } else if (code_unit >= 0xdc00 && code_unit <= 0xdfff) {
        has_lone_surrogate = true;
      }
    }
    if (!has_lone_surrogate) {
      text = std::string_view(encoded, written);
      if (is_ascii != nullptr) *is_ascii = ascii;
      return true;
    }

    overflow_storage.clear();
    const bool encode_inline = utf16_written <= inline_storage.size() / 3;
    if (!encode_inline) {
      if (utf16_written > SIZE_MAX / 3) return false;
      overflow_storage.reserve(utf16_written * 3);
    }
    size_t output_length = 0;
    auto append = [&](char byte) {
      if (encode_inline) {
        inline_storage[output_length++] = byte;
      } else {
        overflow_storage.push_back(byte);
      }
    };
    for (size_t i = 0; i < utf16_written; ++i) {
      uint32_t code_point = utf16[i];
      if (code_point >= 0xd800 && code_point <= 0xdbff &&
          i + 1 < utf16_written) {
        const uint32_t low = utf16[i + 1];
        if (low >= 0xdc00 && low <= 0xdfff) {
          code_point = 0x10000 + ((code_point - 0xd800) << 10) +
                       (low - 0xdc00);
          ++i;
        }
      }
      if (code_point <= 0x7f) {
        append(static_cast<char>(code_point));
      } else if (code_point <= 0x7ff) {
        append(static_cast<char>(0xc0 | (code_point >> 6)));
        append(static_cast<char>(0x80 | (code_point & 0x3f)));
      } else if (code_point <= 0xffff) {
        // Encode lone surrogates as WTF-8 so distinct JS strings stay distinct.
        append(static_cast<char>(0xe0 | (code_point >> 12)));
        append(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
        append(static_cast<char>(0x80 | (code_point & 0x3f)));
      } else {
        append(static_cast<char>(0xf0 | (code_point >> 18)));
        append(static_cast<char>(0x80 | ((code_point >> 12) & 0x3f)));
        append(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
        append(static_cast<char>(0x80 | (code_point & 0x3f)));
      }
    }
    text = encode_inline
        ? std::string_view(inline_storage.data(), output_length)
        : std::string_view(overflow_storage);
    if (is_ascii != nullptr) *is_ascii = false;
    return true;
  }

  static void ThrowKeyError(Napi::Env env) {
    Napi::Error::New(env, "failed to read string key").ThrowAsJavaScriptException();
  }

  size_t Find(std::string_view key) const {
    if (capacity_ == 0) return kNotFound;
    const size_t mask = capacity_ - 1;
    const size_t hash = Hash(key);
    const uint8_t tag = ControlTag(hash);
    uint64_t packed_key = 0;
    const bool is_packable = CompactKey::Encode(key, packed_key);
    size_t index = hash & mask;
    while (buckets_[index] != 0) {
      const uint32_t bucket = buckets_[index];
      if (bucket != kDeletedBucket &&
          (bucket & kDenseTagMask) == (tag & kDenseTagMask)) {
        const size_t slot = DecodeDenseIndex(bucket);
        if (slots_[slot].key.Matches(key, packed_key, is_packable)) return slot;
      }
      index = (index + 1) & mask;
    }
    return kNotFound;
  }

  size_t FindBucket(const CompactKey& key) const {
    const size_t hash = key.Hash();
    const uint8_t tag = ControlTag(hash);
    const size_t mask = capacity_ - 1;
    size_t index = hash & mask;
    while (buckets_[index] != 0) {
      const uint32_t bucket = buckets_[index];
      if (bucket != kDeletedBucket &&
          (bucket & kDenseTagMask) == (tag & kDenseTagMask) &&
          slots_[DecodeDenseIndex(bucket)].key == key) {
        return index;
      }
      index = (index + 1) & mask;
    }
    return kNotFound;
  }

  size_t PackedRecordWidth() const {
    return packed_key_width_ + packed_value_width_;
  }

  size_t FindPacked(std::string_view key, size_t* insertion_bucket = nullptr) const {
    if (packed_buckets_.empty()) return kNotFound;
    const size_t mask = packed_buckets_.size() - 1;
    size_t index = Hash(key) & mask;
    size_t first_deleted = kNotFound;
    while (packed_buckets_[index] != 0) {
      const uint32_t marker = packed_buckets_[index];
      if (marker == kDeletedBucket) {
        if (first_deleted == kNotFound) first_deleted = index;
      } else {
        const size_t record = marker - 1;
        const uint8_t* record_key =
            packed_records_.data() + record * PackedRecordWidth();
        if (key.size() == packed_key_width_ &&
            std::memcmp(record_key, key.data(), packed_key_width_) == 0) {
          if (insertion_bucket) *insertion_bucket = index;
          return record;
        }
      }
      index = (index + 1) & mask;
    }
    if (insertion_bucket) {
      *insertion_bucket = first_deleted == kNotFound ? index : first_deleted;
    }
    return kNotFound;
  }

  void RehashPacked(size_t capacity) {
    std::vector<uint32_t> buckets(capacity, 0);
    const size_t mask = capacity - 1;
    const size_t record_width = PackedRecordWidth();
    for (size_t record = 0; record < size_; ++record) {
      const uint8_t* key_data = packed_records_.data() + record * record_width;
      const std::string_view key(reinterpret_cast<const char*>(key_data), packed_key_width_);
      size_t index = Hash(key) & mask;
      while (buckets[index] != 0) index = (index + 1) & mask;
      buckets[index] = static_cast<uint32_t>(record + 1);
      packed_record_buckets_[record] = static_cast<uint32_t>(index);
    }
    packed_buckets_.swap(buckets);
  }

  void ReservePacked(size_t requested) {
    size_t capacity = packed_buckets_.empty() ? kInitialCapacity : packed_buckets_.size();
    while (requested * 10 >= capacity * 7) capacity *= 2;
    if (packed_buckets_.size() != capacity) RehashPacked(capacity);
    const size_t record_width = PackedRecordWidth();
    if (record_width != 0 && requested <= SIZE_MAX / record_width) {
      packed_records_.reserve(requested * record_width);
    }
    packed_record_buckets_.reserve(requested);
  }

  void SetPackedRecord(std::string_view key, const uint8_t* value) {
    size_t insertion_bucket = 0;
    size_t record = FindPacked(key, &insertion_bucket);
    const size_t record_width = PackedRecordWidth();
    if (record != kNotFound) {
      if (packed_value_width_ != 0) {
        std::memcpy(packed_records_.data() + record * record_width + packed_key_width_,
                    value, packed_value_width_);
      }
      return;
    }
    if ((size_ + 1) * 10 >= packed_buckets_.size() * 7) {
      ReservePacked(size_ + 1);
      FindPacked(key, &insertion_bucket);
    }
    record = size_;
    const size_t offset = record * record_width;
    packed_records_.resize(offset + record_width);
    std::memcpy(packed_records_.data() + offset, key.data(), packed_key_width_);
    if (packed_value_width_ != 0) {
      std::memcpy(packed_records_.data() + offset + packed_key_width_, value,
                  packed_value_width_);
    }
    packed_record_buckets_.push_back(static_cast<uint32_t>(insertion_bucket));
    packed_buckets_[insertion_bucket] = static_cast<uint32_t>(record + 1);
    ++size_;
  }

  bool ErasePacked(std::string_view key) {
    size_t bucket = 0;
    const size_t record = FindPacked(key, &bucket);
    if (record == kNotFound) return false;
    packed_buckets_[bucket] = kDeletedBucket;
    const size_t last_record = size_ - 1;
    const size_t record_width = PackedRecordWidth();
    if (record != last_record) {
      std::memcpy(packed_records_.data() + record * record_width,
                  packed_records_.data() + last_record * record_width, record_width);
      const size_t moved_bucket = packed_record_buckets_[last_record];
      packed_buckets_[moved_bucket] = static_cast<uint32_t>(record + 1);
      packed_record_buckets_[record] = static_cast<uint32_t>(moved_bucket);
    }
    packed_records_.resize(last_record * record_width);
    packed_record_buckets_.pop_back();
    --size_;
    return true;
  }

  void Rehash(size_t capacity) {
    std::vector<uint32_t> new_buckets(capacity, 0);
    const size_t mask = capacity - 1;
    for (size_t slot_index = 0; slot_index < slots_.size(); ++slot_index) {
      Slot& slot = slots_[slot_index];
      const size_t hash = slot.key.Hash();
      size_t index = hash & mask;
      while (new_buckets[index] != 0) index = (index + 1) & mask;
      new_buckets[index] = EncodeDenseBucket(slot_index, hash);
    }
    capacity_ = capacity;
    buckets_.swap(new_buckets);
    tombstones_ = 0;
  }

  void Reserve(size_t requested) {
    size_t capacity = capacity_ == 0 ? kInitialCapacity : capacity_;
    while (requested * 100 >= capacity * kMaxLoadPercent) capacity *= 2;
    if (capacity_ != capacity) Rehash(capacity);
    slots_.Reserve(requested);
  }

  void SetEntry(std::string_view key, Entry entry) {
    if (capacity_ == 0) Reserve(1);
    const size_t hash = Hash(key);
    const uint8_t tag = ControlTag(hash);
    uint64_t packed_key = 0;
    const bool is_packable = CompactKey::Encode(key, packed_key);
    size_t insertion = kNotFound;
    for (;;) {
      const size_t mask = capacity_ - 1;
      size_t index = hash & mask;
      size_t first_deleted = kNotFound;
      for (size_t probes = 0; probes < capacity_; ++probes) {
        if (buckets_[index] == 0) {
          insertion = first_deleted == kNotFound ? index : first_deleted;
          break;
        }
        if (buckets_[index] == kDeletedBucket) {
          if (first_deleted == kNotFound) first_deleted = index;
        } else if ((buckets_[index] & kDenseTagMask) ==
                   (tag & kDenseTagMask)) {
          const size_t slot_index = DecodeDenseIndex(buckets_[index]);
          if (slots_[slot_index].key.Matches(key, packed_key, is_packable)) {
            slots_[slot_index].entry = std::move(entry);
            return;
          }
        }
        index = (index + 1) & mask;
      }
      if (insertion == kNotFound) insertion = first_deleted;
      const bool needs_growth =
          (size_ + 1) * 100 >= capacity_ * kMaxLoadPercent;
      if (needs_growth || tombstones_ > capacity_ / 4 ||
          insertion == kNotFound) {
        if (needs_growth) {
          Reserve(size_ + 1);
        } else {
          Rehash(capacity_);
        }
        insertion = kNotFound;
        continue;
      }
      break;
    }

    Slot slot;
    slot.key.assign(key, &key_arena_);
    slot.entry = std::move(entry);
    const uint32_t dense_index = static_cast<uint32_t>(slots_.size());
    slots_.Push(std::move(slot));
    if (buckets_[insertion] == kDeletedBucket) --tombstones_;
    buckets_[insertion] = EncodeDenseBucket(dense_index, hash);
    ++size_;
  }

  bool Erase(std::string_view key) {
    const size_t dense_index = Find(key);
    if (dense_index == kNotFound) return false;
    const size_t bucket = FindBucket(slots_[dense_index].key);
    buckets_[bucket] = kDeletedBucket;
    --size_;
    ++tombstones_;
    const size_t last = slots_.size() - 1;
    if (dense_index != last) {
      const size_t moved_bucket = FindBucket(slots_[last].key);
      slots_[dense_index] = std::move(slots_[last]);
      buckets_[moved_bucket] =
          EncodeDenseBucket(dense_index, slots_[dense_index].key.Hash());
    }
    slots_.Pop();
    if (tombstones_ > capacity_ / 4) Rehash(capacity_);
    return true;
  }

  void ReleaseSlots() noexcept {
    slots_.Release();
    tiny_buffers_.ReleasePages();
    buffer_storage_.ReleasePages();
    key_arena_.ReleasePages();
    std::vector<uint32_t>().swap(buckets_);
    capacity_ = 0;
    tombstones_ = 0;
  }

  bool CheckOpen(Napi::Env env) const {
    if (!closed_) return true;
    Napi::Error::New(env, "BeyondMap is closed").ThrowAsJavaScriptException();
    return false;
  }

  bool CheckGenericMode(Napi::Env env) const {
    if (!packed_mode_) return true;
    Napi::TypeError::New(env, "packed-mode maps accept packed records only; use clear() to reset")
        .ThrowAsJavaScriptException();
    return false;
  }

  static Napi::Value ToJsValue(Napi::Env env, Entry& entry) {
    if (!entry.IsBuffer()) {
      const std::string& encoded = *entry.String();
      if (entry.IsAscii()) {
        napi_value result;
        const napi_status status = napi_create_string_latin1(
            env, encoded.data(), encoded.size(), &result);
        if (status != napi_ok) return env.Undefined();
        return Napi::Value(env, result);
      }
      std::u16string decoded;
      decoded.reserve(encoded.size());
      for (size_t i = 0; i < encoded.size();) {
        const uint8_t first = static_cast<uint8_t>(encoded[i++]);
        uint32_t code_point;
        if (first < 0x80) {
          code_point = first;
        } else if ((first & 0xe0) == 0xc0) {
          const uint8_t second = static_cast<uint8_t>(encoded[i++]);
          code_point = ((first & 0x1f) << 6) | (second & 0x3f);
        } else if ((first & 0xf0) == 0xe0) {
          const uint8_t second = static_cast<uint8_t>(encoded[i++]);
          const uint8_t third = static_cast<uint8_t>(encoded[i++]);
          code_point = ((first & 0x0f) << 12) | ((second & 0x3f) << 6) |
                       (third & 0x3f);
        } else {
          const uint8_t second = static_cast<uint8_t>(encoded[i++]);
          const uint8_t third = static_cast<uint8_t>(encoded[i++]);
          const uint8_t fourth = static_cast<uint8_t>(encoded[i++]);
          code_point = ((first & 0x07) << 18) | ((second & 0x3f) << 12) |
                       ((third & 0x3f) << 6) | (fourth & 0x3f);
        }
        if (code_point <= 0xffff) {
          decoded.push_back(static_cast<char16_t>(code_point));
        } else {
          code_point -= 0x10000;
          decoded.push_back(static_cast<char16_t>(0xd800 + (code_point >> 10)));
          decoded.push_back(static_cast<char16_t>(0xdc00 + (code_point & 0x3ff)));
        }
      }
      napi_value result;
      const napi_status status = napi_create_string_utf16(
          env, reinterpret_cast<const char16_t*>(decoded.data()),
          decoded.size(), &result);
      if (status != napi_ok) return env.Undefined();
      return Napi::Value(env, result);
    }
    const size_t length = entry.BufferLength();
    if (length == 0) return Napi::Buffer<uint8_t>::New(env, 0);
    entry.RetainBuffer();
    const char* data = entry.BufferData();
    void* hint = entry.BufferHint();
    napi_value result;
    const napi_status status = napi_create_external_buffer(
        env, length, const_cast<char*>(data), &BeyondMap::FinalizeBufferStorage,
        hint, &result);
    if (status != napi_ok) {
      entry.ReleaseBuffer();
      Napi::Error::New(env, "failed to create external Buffer")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    return Napi::Value(env, result);
  }

  static void FinalizeBufferStorage(napi_env, void*, void* hint) {
    const uintptr_t tag =
        reinterpret_cast<uintptr_t>(hint) & Entry::kTagMask;
    if (tag == Entry::kTinyBufferTag) {
      TinyBufferArena::Release(hint);
    } else if (tag == Entry::kArenaBufferTag) {
      BufferStorageArena::Release(reinterpret_cast<BufferStorage*>(
          reinterpret_cast<uintptr_t>(hint) & ~Entry::kTagMask));
    } else {
      static_cast<BufferStorage*>(hint)->Release();
    }
  }

  Napi::Value Set(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (!CheckGenericMode(env)) return env.Undefined();
    if (info.Length() != 2 || !info[0].IsString()) {
      Napi::TypeError::New(env, "set expects a string key and string or byte value")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }

    std::array<char, 256> key_storage;
    std::array<char, 256> value_storage;
    std::string overflow_key;
    std::string overflow_value;
    std::string_view key_view;
    std::string_view value_view;
    bool value_is_ascii = false;
    if (!ReadUtf8(env, info[0], key_storage, overflow_key, key_view)) {
      ThrowKeyError(env);
      return env.Undefined();
    }
    Entry entry;
    if (info[1].IsString()) {
      if (!ReadUtf8(env, info[1], value_storage, overflow_value, value_view,
                     &value_is_ascii)) {
        ThrowKeyError(env);
        return env.Undefined();
      }
      entry.SetString(value_view, value_is_ascii);
    } else if (info[1].IsBuffer()) {
      Napi::Buffer<uint8_t> value = info[1].As<Napi::Buffer<uint8_t>>();
      entry.SetBuffer(reinterpret_cast<const char*>(value.Data()), value.Length(),
                      &tiny_buffers_, &buffer_storage_);
    } else if (info[1].IsTypedArray()) {
      Napi::TypedArray value = info[1].As<Napi::TypedArray>();
      if (value.TypedArrayType() != napi_uint8_array &&
          value.TypedArrayType() != napi_uint8_clamped_array) {
        Napi::TypeError::New(env, "value must be a string, Buffer, or Uint8Array")
            .ThrowAsJavaScriptException();
        return env.Undefined();
      }
      Napi::Uint8Array bytes = info[1].As<Napi::Uint8Array>();
      entry.SetBuffer(reinterpret_cast<const char*>(bytes.Data()),
                      bytes.ElementLength(), &tiny_buffers_, &buffer_storage_);
    } else {
      Napi::TypeError::New(env, "value must be a string, Buffer, or Uint8Array")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    SetEntry(key_view, std::move(entry));
    return info.This();
  }

  Napi::Value Get(const Napi::CallbackInfo& info) {
    return GetImpl(info, false);
  }

  Napi::Value GetCopy(const Napi::CallbackInfo& info) {
    return GetImpl(info, true);
  }

  Napi::Value GetImpl(const Napi::CallbackInfo& info, bool copy_buffer) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (info.Length() != 1 || !info[0].IsString()) {
      Napi::TypeError::New(env, "get expects a string key").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    std::array<char, 256> inline_key;
    std::string overflow_key;
    std::string_view key;
    if (!ReadUtf8(env, info[0], inline_key, overflow_key, key)) {
      ThrowKeyError(env);
      return env.Undefined();
    }
    if (packed_mode_) {
      const size_t record = FindPacked(key);
      if (record == kNotFound) return env.Undefined();
      const size_t offset = record * PackedRecordWidth() + packed_key_width_;
      return Napi::Buffer<uint8_t>::Copy(
          env, packed_records_.data() + offset, packed_value_width_);
    }
    size_t index = Find(key);
    if (index == kNotFound) return env.Undefined();
    Entry& entry = slots_[index].entry;
    if (copy_buffer && entry.IsBuffer()) {
      return Napi::Buffer<uint8_t>::Copy(
          env, reinterpret_cast<const uint8_t*>(entry.BufferData()),
          entry.BufferLength());
    }
    return ToJsValue(env, entry);
  }

  Napi::Value SetMany(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (!CheckGenericMode(env)) return env.Undefined();
    if (info.Length() != 2 || !info[0].IsArray() || !info[1].IsArray()) {
      Napi::TypeError::New(env, "setMany expects key and value arrays")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    Napi::Array keys = info[0].As<Napi::Array>();
    Napi::Array values = info[1].As<Napi::Array>();
    if (keys.Length() != values.Length()) {
      Napi::RangeError::New(env, "key and value arrays must have equal lengths")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }

    Reserve(size_ + keys.Length());
    std::array<char, 256> key_storage;
    std::array<char, 256> value_storage;
    std::string overflow_key;
    std::string overflow_value;
    bool value_is_ascii = false;
    for (uint32_t i = 0; i < keys.Length(); ++i) {
      Napi::Value key_value = keys.Get(i);
      Napi::Value value = values.Get(i);
      if (!key_value.IsString() || !value.IsString()) {
        Napi::TypeError::New(env, "setMany currently accepts only string keys and values")
            .ThrowAsJavaScriptException();
        return env.Undefined();
      }
      std::string_view key_view;
      std::string_view value_view;
      if (!ReadUtf8(env, key_value, key_storage, overflow_key, key_view) ||
          !ReadUtf8(env, value, value_storage, overflow_value, value_view,
                     &value_is_ascii)) {
        ThrowKeyError(env);
        return env.Undefined();
      }
      Entry entry;
      entry.SetString(value_view, value_is_ascii);
      SetEntry(key_view, std::move(entry));
    }
    return info.This();
  }

  Napi::Value SetManyPacked(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (info.Length() != 4 || !info[0].IsBuffer() || !info[1].IsBuffer() ||
        !info[2].IsNumber() || !info[3].IsNumber()) {
      Napi::TypeError::New(
          env, "setManyPacked expects key/value Buffers and key/value widths")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const double key_width_number = info[2].As<Napi::Number>().DoubleValue();
    const double value_width_number = info[3].As<Napi::Number>().DoubleValue();
    if (key_width_number < 1 || value_width_number < 0 ||
        key_width_number > UINT32_MAX || value_width_number > UINT32_MAX ||
        key_width_number != static_cast<uint32_t>(key_width_number) ||
        value_width_number != static_cast<uint32_t>(value_width_number)) {
      Napi::RangeError::New(env, "packed widths must be non-negative integers (key width > 0)")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const size_t key_width = static_cast<size_t>(key_width_number);
    const size_t value_width = static_cast<size_t>(value_width_number);
    if (value_width > SIZE_MAX - key_width) {
      Napi::RangeError::New(env, "packed record width is too large")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    Napi::Buffer<uint8_t> keys = info[0].As<Napi::Buffer<uint8_t>>();
    Napi::Buffer<uint8_t> values = info[1].As<Napi::Buffer<uint8_t>>();
    if (keys.Length() % key_width != 0) {
      Napi::RangeError::New(env, "packed key buffer length must be divisible by key width")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const size_t count = keys.Length() / key_width;
    if (value_width != 0 && count > SIZE_MAX / value_width) {
      Napi::RangeError::New(env, "packed value buffer is too large")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (values.Length() != count * value_width) {
      Napi::RangeError::New(env, "packed value buffer length does not match entry count")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const size_t record_width = key_width + value_width;
    if (record_width != 0 && count > SIZE_MAX / record_width) {
      Napi::RangeError::New(env, "packed record buffer is too large")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (count > SIZE_MAX - size_) {
      Napi::RangeError::New(env, "packed batch would exceed maximum entry count")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }

    if (!packed_mode_) {
      if (size_ != 0) {
        Napi::TypeError::New(env, "packed records cannot be mixed with string map entries")
            .ThrowAsJavaScriptException();
        return env.Undefined();
      }
      packed_mode_ = true;
      packed_key_width_ = key_width;
      packed_value_width_ = value_width;
    } else if (packed_key_width_ != key_width || packed_value_width_ != value_width) {
      Napi::RangeError::New(env, "packed widths must match the first packed batch")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (size_ > UINT32_MAX - 1 || count > (UINT32_MAX - 1) - size_) {
      Napi::RangeError::New(env, "packed map exceeds its maximum record count")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    ReservePacked(size_ + count);
    for (size_t i = 0; i < count; ++i) {
      const char* key_data = reinterpret_cast<const char*>(keys.Data() + i * key_width);
      const std::string_view key(key_data, key_width);
      const uint8_t* value_data =
          value_width == 0 ? nullptr : values.Data() + i * value_width;
      SetPackedRecord(key, value_data);
    }
    return info.This();
  }

  Napi::Value GetMany(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (info.Length() != 1 || !info[0].IsArray()) {
      Napi::TypeError::New(env, "getMany expects an array of string keys")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    Napi::Array keys = info[0].As<Napi::Array>();
    Napi::Array result = Napi::Array::New(env, keys.Length());
    for (uint32_t i = 0; i < keys.Length(); ++i) {
      Napi::Value key = keys.Get(i);
      if (!key.IsString()) {
        Napi::TypeError::New(env, "getMany expects an array of string keys")
            .ThrowAsJavaScriptException();
        return env.Undefined();
      }
      std::array<char, 256> inline_key;
      std::string overflow_key;
      std::string_view key_string;
      if (!ReadUtf8(env, key, inline_key, overflow_key, key_string)) {
        ThrowKeyError(env);
        return env.Undefined();
      }
      if (packed_mode_) {
        const size_t record = FindPacked(key_string);
        if (record == kNotFound) {
          result.Set(i, env.Undefined());
        } else {
          const size_t offset = record * PackedRecordWidth() + packed_key_width_;
          result.Set(i, Napi::Buffer<uint8_t>::Copy(
                            env, packed_records_.data() + offset, packed_value_width_));
        }
        continue;
      }
      size_t index = Find(key_string);
      if (index == kNotFound) {
        result.Set(i, env.Undefined());
        continue;
      }
      Entry& entry = slots_[index].entry;
      result.Set(i, ToJsValue(env, entry));
    }
    return result;
  }

  Napi::Value GetManyPacked(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (info.Length() != 2 || !info[0].IsBuffer() || !info[1].IsBuffer()) {
      Napi::TypeError::New(env, "getManyPacked expects packed key and output Buffers")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (!packed_mode_) {
      Napi::TypeError::New(env, "getManyPacked requires a packed-mode map")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    Napi::Buffer<uint8_t> keys = info[0].As<Napi::Buffer<uint8_t>>();
    Napi::Buffer<uint8_t> output = info[1].As<Napi::Buffer<uint8_t>>();
    if (keys.Length() % packed_key_width_ != 0) {
      Napi::RangeError::New(env, "packed key buffer length must be divisible by key width")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const size_t count = keys.Length() / packed_key_width_;
    if (packed_value_width_ == SIZE_MAX ||
        count > SIZE_MAX / (packed_value_width_ + 1)) {
      Napi::RangeError::New(env, "packed output buffer is too large")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const size_t output_width = packed_value_width_ + 1;
    if (output.Length() != count * output_width) {
      Napi::RangeError::New(
          env, "output buffer must contain one presence byte and one fixed-width value per key")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const uintptr_t keys_start = reinterpret_cast<uintptr_t>(keys.Data());
    const uintptr_t output_start = reinterpret_cast<uintptr_t>(output.Data());
    if (keys.Length() != 0 && output.Length() != 0 &&
        keys_start < output_start + output.Length() &&
        output_start < keys_start + keys.Length()) {
      Napi::RangeError::New(env, "key and output buffers must not overlap")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    uint8_t* output_data = output.Data();
    if (output.Length() != 0) std::memset(output_data, 0, output.Length());
    for (size_t i = 0; i < count; ++i) {
      const char* key_data =
          reinterpret_cast<const char*>(keys.Data() + i * packed_key_width_);
      const std::string_view key(key_data, packed_key_width_);
      const size_t record = FindPacked(key);
      if (record == kNotFound) continue;
      uint8_t* result = output_data + i * output_width;
      result[0] = 1;
      if (packed_value_width_ != 0) {
        const uint8_t* value = packed_records_.data() +
                               record * PackedRecordWidth() + packed_key_width_;
        std::memcpy(result + 1, value, packed_value_width_);
      }
    }
    return output;
  }

  Napi::Value HasManyPacked(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (info.Length() != 2 || !info[0].IsBuffer() || !info[1].IsBuffer()) {
      Napi::TypeError::New(env, "hasManyPacked expects packed key and output Buffers")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (!packed_mode_) {
      Napi::TypeError::New(env, "hasManyPacked requires a packed-mode map")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    Napi::Buffer<uint8_t> keys = info[0].As<Napi::Buffer<uint8_t>>();
    Napi::Buffer<uint8_t> output = info[1].As<Napi::Buffer<uint8_t>>();
    if (keys.Length() % packed_key_width_ != 0) {
      Napi::RangeError::New(env, "packed key buffer length must be divisible by key width")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const size_t count = keys.Length() / packed_key_width_;
    if (output.Length() != count) {
      Napi::RangeError::New(env, "output buffer must contain one byte per packed key")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const uintptr_t keys_start = reinterpret_cast<uintptr_t>(keys.Data());
    const uintptr_t output_start = reinterpret_cast<uintptr_t>(output.Data());
    if (keys.Length() != 0 && output.Length() != 0 &&
        keys_start < output_start + output.Length() &&
        output_start < keys_start + keys.Length()) {
      Napi::RangeError::New(env, "key and output buffers must not overlap")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    uint8_t* output_data = output.Data();
    for (size_t i = 0; i < count; ++i) {
      const char* key_data =
          reinterpret_cast<const char*>(keys.Data() + i * packed_key_width_);
      output_data[i] =
          FindPacked(std::string_view(key_data, packed_key_width_)) == kNotFound ? 0 : 1;
    }
    return output;
  }

  Napi::Value Has(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (info.Length() != 1 || !info[0].IsString()) {
      Napi::TypeError::New(env, "has expects a string key").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    std::array<char, 256> inline_key;
    std::string overflow_key;
    std::string_view key;
    if (!ReadUtf8(env, info[0], inline_key, overflow_key, key)) {
      ThrowKeyError(env);
      return env.Undefined();
    }
    return Napi::Boolean::New(
        env, packed_mode_ ? FindPacked(key) != kNotFound : Find(key) != kNotFound);
  }

  Napi::Value Delete(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!CheckOpen(env)) return env.Undefined();
    if (info.Length() != 1 || !info[0].IsString()) {
      Napi::TypeError::New(env, "delete expects a string key").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    std::array<char, 256> inline_key;
    std::string overflow_key;
    std::string_view key;
    if (!ReadUtf8(env, info[0], inline_key, overflow_key, key)) {
      ThrowKeyError(env);
      return env.Undefined();
    }
    return Napi::Boolean::New(env, packed_mode_ ? ErasePacked(key) : Erase(key));
  }

  Napi::Value Clear(const Napi::CallbackInfo& info) {
    if (!CheckOpen(info.Env())) return info.Env().Undefined();
    if (packed_mode_) {
      std::vector<uint32_t>().swap(packed_buckets_);
      std::vector<uint8_t>().swap(packed_records_);
      std::vector<uint32_t>().swap(packed_record_buckets_);
      packed_key_width_ = 0;
      packed_value_width_ = 0;
      packed_mode_ = false;
      size_ = 0;
      return info.Env().Undefined();
    }
    slots_.Clear();
    key_arena_.Reset();
    buffer_storage_.Reset();
    std::fill(buckets_.begin(), buckets_.end(), 0);
    size_ = 0;
    tombstones_ = 0;
    return info.Env().Undefined();
  }

  Napi::Value MemoryUsage(const Napi::CallbackInfo& info) {
    if (!CheckOpen(info.Env())) return info.Env().Undefined();
    uint64_t payload = 0;
    if (packed_mode_) {
      payload = packed_records_.size();
    } else {
      for (size_t i = 0; i < slots_.size(); ++i) {
        const Slot& slot = slots_[i];
        payload += slot.key.size() +
                   (slot.entry.IsBuffer() ? slot.entry.BufferLength()
                                          : slot.entry.String()->size());
      }
    }
    Napi::Object result = Napi::Object::New(info.Env());
    result.Set("payloadBytes", Napi::Number::New(info.Env(), static_cast<double>(payload)));
    result.Set("entries", Napi::Number::New(info.Env(), static_cast<double>(size_)));
    return result;
  }

  Napi::Value Close(const Napi::CallbackInfo& info) {
    if (!closed_) {
      ReleaseSlots();
      std::vector<uint32_t>().swap(packed_buckets_);
      std::vector<uint8_t>().swap(packed_records_);
      std::vector<uint32_t>().swap(packed_record_buckets_);
      size_ = 0;
      closed_ = true;
    }
    return info.Env().Undefined();
  }

  Napi::Value Size(const Napi::CallbackInfo& info) {
    if (!CheckOpen(info.Env())) return info.Env().Undefined();
    return Napi::Number::New(info.Env(), static_cast<double>(size_));
  }
};

}  // namespace

Napi::Object Init(Napi::Env env, Napi::Object exports) {
  return BeyondMap::Init(env, exports);
}

NODE_API_MODULE(beyond_heap, Init)
