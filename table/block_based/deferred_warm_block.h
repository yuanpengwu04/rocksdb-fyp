#pragma once

#include "table/format.h"
#include "table/block_based/block_type.h"

namespace ROCKSDB_NAMESPACE {

struct DeferredWarmBlock {
  BlockHandle handle;
  BlockType block_type;
};

}  // namespace ROCKSDB_NAMESPACE
