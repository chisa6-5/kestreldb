#pragma once

#include <memory>
#include <vector>

#include "kestreldb/iterator.h"

namespace kestreldb {

// Creates an InternalKey-ordered K-way merging iterator across all child iterators.
std::unique_ptr<Iterator> NewMergingIterator(
    std::vector<std::unique_ptr<Iterator>> children);

}  // namespace kestreldb
