//===- SymbolTable.h --------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_MACHO_SYMBOL_TABLE_H
#define LLD_MACHO_SYMBOL_TABLE_H

#include "Symbols.h"

#include "lld/Common/LLVM.h"
#include "llvm/ADT/CachedHashString.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Object/Archive.h"
#include <array>
#include <atomic>
#include <thread>

namespace lld::macho {

class ArchiveFile;
class DylibFile;
class InputFile;
class ObjFile;
class InputSection;
class MachHeaderSection;
class Symbol;
class Defined;
class Undefined;

/*
 * Note that the SymbolTable handles name collisions by calling
 * replaceSymbol(), which does an in-place update of the Symbol via `placement
 * new`. Therefore, there is no need to update any relocations that hold
 * pointers the "old" Symbol -- they will automatically point to the new one.
 */
class SymbolTable {
public:
  Defined *addDefined(llvm::CachedHashStringRef name, InputFile *,
                      InputSection *, uint64_t value, uint64_t size,
                      bool isWeakDef, bool isPrivateExtern,
                      bool isReferencedDynamically, bool noDeadStrip,
                      bool isWeakDefCanBeHidden, bool isCold = false);
  Defined *addDefined(StringRef name, InputFile *file, InputSection *isec,
                      uint64_t value, uint64_t size, bool isWeakDef,
                      bool isPrivateExtern, bool isReferencedDynamically,
                      bool noDeadStrip, bool isWeakDefCanBeHidden,
                      bool isCold = false) {
    return addDefined(llvm::CachedHashStringRef(name), file, isec, value, size,
                      isWeakDef, isPrivateExtern, isReferencedDynamically,
                      noDeadStrip, isWeakDefCanBeHidden, isCold);
  }

  Defined *aliasDefined(Defined *src, StringRef target, InputFile *newFile,
                        bool makePrivateExtern = false);

  Symbol *addUndefined(llvm::CachedHashStringRef name, InputFile *,
                       bool isWeakRef);
  Symbol *addUndefined(StringRef name, InputFile *file, bool isWeakRef) {
    return addUndefined(llvm::CachedHashStringRef(name), file, isWeakRef);
  }

  Symbol *addCommon(llvm::CachedHashStringRef name, InputFile *, uint64_t size,
                    uint32_t align, bool isPrivateExtern);
  Symbol *addCommon(StringRef name, InputFile *file, uint64_t size,
                    uint32_t align, bool isPrivateExtern) {
    return addCommon(llvm::CachedHashStringRef(name), file, size, align,
                     isPrivateExtern);
  }

  Symbol *addDylib(llvm::CachedHashStringRef name, DylibFile *file,
                   bool isWeakDef, bool isTlv);
  Symbol *addDylib(StringRef name, DylibFile *file, bool isWeakDef,
                   bool isTlv) {
    return addDylib(llvm::CachedHashStringRef(name), file, isWeakDef, isTlv);
  }
  Symbol *addDynamicLookup(StringRef name);

  Defined *addSynthetic(StringRef name, InputSection *, uint64_t value,
                        bool isPrivateExtern, bool includeInSymtab,
                        bool referencedDynamically);

  ArrayRef<Symbol *> getSymbols() const { return symVector; }
  Symbol *find(llvm::CachedHashStringRef name);
  Symbol *find(StringRef name) { return find(llvm::CachedHashStringRef(name)); }

  using EventKey = uint64_t;
  static EventKey makeEventKey(uint32_t batch, uint32_t file, uint32_t event) {
    return (EventKey(batch) << 48) | (EventKey(file) << 24) | event;
  }
  void beginBatch() { ++batch; }
  void endBatch();
  void beginParallelFold();
  void finishParallelFold();
  uint32_t currentBatch() const { return batch; }

  Symbol *addDefinedFold(EventKey key, llvm::CachedHashStringRef name,
                         InputFile *file, InputSection *isec, uint64_t value,
                         uint64_t size, bool isWeakDef, bool isPrivateExtern,
                         bool isReferencedDynamically, bool noDeadStrip,
                         bool isWeakDefCanBeHidden, bool isCold = false);
  Symbol *addUndefinedFold(EventKey key, llvm::CachedHashStringRef name,
                           InputFile *file, bool isWeakRef);
  Symbol *addCommonFold(EventKey key, llvm::CachedHashStringRef name,
                        InputFile *file, uint64_t size, uint32_t align,
                        bool isPrivateExtern);
  Symbol *addDylibFold(EventKey key, llvm::CachedHashStringRef name,
                       DylibFile *file, bool isWeakDef, bool isTlv);

  static constexpr unsigned shardBits = 8;
  static constexpr size_t numShards = 1 << shardBits;
  void initSharding(bool enable) { shardMask = enable ? (numShards - 1) : 0; }
  size_t shardIndex(llvm::CachedHashStringRef name) const {
    return (name.hash() >> (32 - shardBits)) & shardMask;
  }

  struct Transplant {
    EventKey key;
    InputSection *fromIsec;
    Symbol *targetSym;
    Defined *skip;
    uint64_t fromOff;
  };
  std::vector<Transplant> takeTransplants();
  static void applyTransplant(const Transplant &t);

  void reportDuplicateSymbols();

  struct DuplicateSymbolDiag {
    EventKey key;
    const InputFile *file1;
    const InputSection *isec1;
    uint64_t value1;
    const InputFile *file2;
    const InputSection *isec2;
    uint64_t value2;
    const Symbol *sym;
  };

private:
  struct SpinLock {
    std::atomic<uint8_t> flag{0};
    void lock() {
      if (!flag.exchange(1, std::memory_order_acquire))
        return;
      for (unsigned spins = 0;;) {
        while (flag.load(std::memory_order_relaxed)) {
          if (++spins >= 64) {
            std::this_thread::yield();
            spins = 0;
          } else {
#if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield" ::: "memory");
#endif
          }
        }
        if (!flag.exchange(1, std::memory_order_acquire))
          return;
      }
    }
    void unlock() { flag.store(0, std::memory_order_release); }
  };

  struct LockGuard {
    SpinLock &l;
    explicit LockGuard(SpinLock &l) : l(l) { l.lock(); }
    ~LockGuard() { l.unlock(); }
  };

  std::pair<Symbol *, bool> insert(llvm::CachedHashStringRef name,
                                   const InputFile *);
  std::pair<Symbol *, bool> insert(StringRef name, const InputFile *file) {
    return insert(llvm::CachedHashStringRef(name), file);
  }
  struct alignas(64) Shard {
    SpinLock lock;
    llvm::DenseMap<llvm::CachedHashStringRef, Symbol *> map;
    std::vector<Symbol *> pending;
    std::vector<Symbol *> touched;
    std::vector<Transplant> transplants;
    std::vector<DuplicateSymbolDiag> dupSymDiags;
  };
  void recordTransplant(Shard &shard, EventKey key, InputSection *fromIsec,
                        Symbol *targetSym, Defined *skip, uint64_t fromOff);
  EventKey nextDriverKey() { return makeEventKey(batch, 0, driverCounter++); }
  std::array<Shard, numShards> shards;
  Shard &shardFor(llvm::CachedHashStringRef name) {
    return shards[shardIndex(name)];
  }

  size_t shardMask = numShards - 1;
  uint32_t batch = 0;
  uint32_t driverCounter = 0;
  std::vector<Symbol *> symVector;
};

void reportPendingUndefinedSymbols();
void reportPendingDuplicateSymbols();

// Call reportPendingUndefinedSymbols() to emit diagnostics.
void treatUndefinedSymbol(const Undefined &, StringRef source);
void treatUndefinedSymbol(const Undefined &, const InputSection *,
                          uint64_t offset);

extern std::unique_ptr<SymbolTable> symtab;

} // namespace lld::macho

#endif
