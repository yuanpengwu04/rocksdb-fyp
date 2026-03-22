#pragma once

#include <atomic>
#include <memory>
#include <vector>
#include "cache/cache_key.h"
#include "cache/cache_reservation_manager.h"
#include "table/format.h"

namespace ROCKSDB_NAMESPACE {

struct DeferredCacheBlock {
    CacheKey cache_key;
    BlockContents block_contents;
};

struct DeferredFileBlocks {
    std::vector<DeferredCacheBlock> blocks;
    size_t reserved_charge = 0;
};

// Shared budget tracker for deferred warm blocks across all sub-compactions.
// Created once per CompactionJob and passed to every DeferredWarmBlocks
// instance via InitCacheReservation().
struct DeferredWarmBudget {
    // Current total reservation across ALL sub-compactions (bytes).
    std::atomic<size_t> total_reserved{0};
    // Maximum allowed reservation (set to cache_capacity * kMaxFraction).
    size_t max_bytes{0};

    explicit DeferredWarmBudget(size_t cache_capacity, double max_fraction)
        : max_bytes(static_cast<size_t>(cache_capacity * max_fraction)) {}

    // Try to reserve `delta` bytes.  Returns false if the budget would
    // be exceeded.  Uses CAS loop for thread safety across sub-compactions.
    bool TryReserve(size_t delta) {
        size_t cur = total_reserved.load(std::memory_order_relaxed);
        do {
            if (cur + delta > max_bytes) {
                return false;
            }
        } while (!total_reserved.compare_exchange_weak(
            cur, cur + delta, std::memory_order_relaxed));
        return true;
    }

    void Release(size_t delta) {
        total_reserved.fetch_sub(delta, std::memory_order_relaxed);
    }
};

class DeferredWarmBlocks {
public:
    // Maximum fraction of block cache capacity that deferred warm blocks
    // are allowed to occupy (across ALL sub-compactions combined).
    static constexpr double kMaxCacheFraction = 0.10;

    DeferredWarmBlocks() = default;

    // Release cache reservation upon destruction, such as when compaction is aborted
    ~DeferredWarmBlocks() {
        ReleaseCacheReservation().PermitUncheckedError();
    }

    // Move-only: BlockContents is not copyable.
    DeferredWarmBlocks(const DeferredWarmBlocks&) = delete;
    DeferredWarmBlocks& operator=(const DeferredWarmBlocks&) = delete;
    
    DeferredWarmBlocks(DeferredWarmBlocks&& other) noexcept
        : file_blocks_(std::move(other.file_blocks_)),
          cache_(std::move(other.cache_)),
          budget_(std::move(other.budget_)),
          cache_res_mgr_(std::move(other.cache_res_mgr_)),
          current_file_charge_(other.current_file_charge_),
          total_reservation_(other.total_reservation_) {
        // Prevent moved-from object from leaking memory budgets via destruction
        other.current_file_charge_ = 0;
        other.total_reservation_ = 0;
    }
    
    DeferredWarmBlocks& operator=(DeferredWarmBlocks&& other) noexcept {
        if (this != &other) {
            // Guarantee existing reservations are cleared prior to overwrite
            ReleaseCacheReservation().PermitUncheckedError();
            
            file_blocks_ = std::move(other.file_blocks_);
            cache_ = std::move(other.cache_);
            budget_ = std::move(other.budget_);
            cache_res_mgr_ = std::move(other.cache_res_mgr_);
            
            current_file_charge_ = other.current_file_charge_;
            total_reservation_ = other.total_reservation_;
            
            other.current_file_charge_ = 0;
            other.total_reservation_ = 0;
        }
        return *this;
    }

    // Initialize cache reservation with the given block cache and
    // shared budget.  The budget is shared across all sub-compactions
    // in the same CompactionJob.
    void InitCacheReservation(std::shared_ptr<Cache> cache,
                              std::shared_ptr<DeferredWarmBudget> budget = nullptr) {
        if (cache) {
            cache_ = cache;
            budget_ = budget;
            cache_res_mgr_ = std::make_shared<
                CacheReservationManagerImpl<
                    CacheEntryRole::kDeferredWarmBlock>>(cache);
        }
    }

    // Update cache reservation by the given delta (bytes).
    // Called from builder when a deferred block is saved.
    // Enforces that total reservation (across all sub-compactions)
    // does not exceed kMaxCacheFraction of the block cache capacity.
    Status UpdateCacheReservation(size_t delta, bool increase) {
        if (cache_res_mgr_) {
            size_t new_total = increase ? (total_reservation_ + delta) 
                                        : (total_reservation_ >= delta ? total_reservation_ - delta : 0);
            // Check the shared budget before reserving.
            if (increase && budget_) {
                if (!budget_->TryReserve(delta)) {
                    return Status::MemoryLimit(
                        "Deferred warm blocks exceed cache budget");
                }
            }
            Status s = cache_res_mgr_->UpdateCacheReservation(new_total);
            if (s.ok()) {
                if (!increase && budget_) {
                    size_t released_amount = total_reservation_ - new_total;
                    budget_->Release(released_amount);
                }
                total_reservation_ = new_total;
                if (increase) {
                    current_file_charge_ += delta;
                }
            } else if (increase && budget_) {
                // CacheReservationManager failed; roll back the budget.
                budget_->Release(delta);
            }
            return s;
        }
        return Status::OK();
    }

    void AddFileBlocks(std::vector<DeferredCacheBlock>&& blocks) {
        file_blocks_.push_back({std::move(blocks), current_file_charge_});
        current_file_charge_ = 0;
    }

    std::vector<DeferredFileBlocks>& GetFileBlocks() { return file_blocks_; }
    const std::vector<DeferredFileBlocks>& GetFileBlocks() const { return file_blocks_; }

    bool Empty() const { return file_blocks_.empty(); }

    bool IsReservationInitialized() const { return cache_res_mgr_ != nullptr; }

    // Release all cache reservation (e.g. on compaction failure).
    Status ReleaseCacheReservation() {
        if (cache_res_mgr_) {
            // Release the shared budget for our portion.
            if (budget_ && total_reservation_ > 0) {
                budget_->Release(total_reservation_);
            }
            total_reservation_ = 0;
            return cache_res_mgr_->UpdateCacheReservation(0);
        }
        return Status::OK();
    }

private:
    std::vector<DeferredFileBlocks> file_blocks_;
    std::shared_ptr<Cache> cache_;
    std::shared_ptr<DeferredWarmBudget> budget_;
    std::shared_ptr<CacheReservationManager> cache_res_mgr_;
    // Per-file charge accumulator, reset when AddFileBlocks is called.
    size_t current_file_charge_ = 0;
    // Total currently reserved charge for THIS sub-compaction.
    size_t total_reservation_ = 0;
};

}  // namespace ROCKSDB_NAMESPACE