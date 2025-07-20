#include "storage/bplustree.h"
#include "common/logger.h"
#include <algorithm>
#include <cstring>

namespace minidb {

BPlusTree::BPlusTree(BufferPoolManager* buffer_pool)
    : buffer_pool_(buffer_pool), root_page_id_(INVALID_PAGE_ID) {

    if (buffer_pool == nullptr) {
        throw std::invalid_argument("BufferPoolManager cannot be null");
    }

    LOG_INFO("BPlusTree created");
}

Status BPlusTree::insert(int64_t key, const std::string& value) {
    std::lock_guard<std::mutex> lock(latch_);

    // If tree is empty, create root
    if (isEmpty()) {
        initializeTree();
    }

    // Find the leaf page where key should be inserted
    Page* leaf_page = findLeafPage(key);
    if (leaf_page == nullptr) {
        return Status::IO_ERROR;
    }

    // Read existing pairs
    auto pairs = readLeafPairs(leaf_page);

    // Check if key already exists
    for (const auto& pair : pairs) {
        if (pair.key == key) {
            buffer_pool_->unpinPage(leaf_page->getPageId(), false);
            return Status::DUPLICATE_KEY;
        }
    }

    // Check if we need to split
    const size_t max_pairs = BPLUSTREE_LEAF_MAX_SIZE;
    if (pairs.size() < max_pairs) {
        // Insert directly
        return insertIntoLeaf(leaf_page, key, value);
    } else {
        // Need to split
        return splitLeafAndInsert(leaf_page, key, value);
    }
}

std::optional<std::string> BPlusTree::search(int64_t key) {
    std::lock_guard<std::mutex> lock(latch_);

    if (isEmpty()) {
        return std::nullopt;
    }

    // Find the leaf page
    Page* leaf_page = findLeafPage(key);
    if (leaf_page == nullptr) {
        return std::nullopt;
    }

    // Read pairs and search
    auto pairs = readLeafPairs(leaf_page);

    for (const auto& pair : pairs) {
        if (pair.key == key) {
            std::string result = pair.value;
            buffer_pool_->unpinPage(leaf_page->getPageId(), false);
            return result;
        }
    }

    buffer_pool_->unpinPage(leaf_page->getPageId(), false);
    return std::nullopt;
}

Status BPlusTree::remove(int64_t key) {
    // TODO: Implement deletion with merging/redistribution
    LOG_WARN("B+ Tree deletion not yet implemented");
    return Status::INVALID_ARGUMENT;
}

std::vector<KeyValuePair> BPlusTree::rangeScan(int64_t start_key, int64_t end_key) {
    std::lock_guard<std::mutex> lock(latch_);

    std::vector<KeyValuePair> results;

    if (isEmpty()) {
        return results;
    }

    // Find the leaf page containing start_key
    Page* leaf_page = findLeafPage(start_key);
    if (leaf_page == nullptr) {
        return results;
    }

    // Scan through leaf pages
    while (leaf_page != nullptr) {
        auto pairs = readLeafPairs(leaf_page);

        for (const auto& pair : pairs) {
            if (pair.key >= start_key && pair.key <= end_key) {
                results.push_back(pair);
            } else if (pair.key > end_key) {
                // Done scanning
                buffer_pool_->unpinPage(leaf_page->getPageId(), false);
                return results;
            }
        }

        // Move to next leaf page
        BPlusTreeLeafNode* leaf_node = reinterpret_cast<BPlusTreeLeafNode*>(
            leaf_page->getDataArea());

        page_id_t next_page_id = leaf_node->next_leaf_page_id;
        buffer_pool_->unpinPage(leaf_page->getPageId(), false);

        if (next_page_id == INVALID_PAGE_ID) {
            break;
        }

        leaf_page = buffer_pool_->fetchPage(next_page_id);
    }

    return results;
}

Page* BPlusTree::findLeafPage(int64_t key) {
    if (isEmpty()) {
        return nullptr;
    }

    page_id_t current_page_id = root_page_id_;

    while (current_page_id != INVALID_PAGE_ID) {
        Page* page = buffer_pool_->fetchPage(current_page_id);
        if (page == nullptr) {
            return nullptr;
        }

        char* data = page->getDataArea();
        BPlusTreeNodeType* node_type = reinterpret_cast<BPlusTreeNodeType*>(data);

        if (*node_type == BPlusTreeNodeType::LEAF_NODE) {
            // Found leaf page
            return page;
        }

        // Internal node - navigate to child
        auto pairs = readInternalPairs(page);

        // Find the child to descend to
        page_id_t child_page_id = INVALID_PAGE_ID;

        // The first pointer (leftmost child)
        BPlusTreeInternalNode* internal = reinterpret_cast<BPlusTreeInternalNode*>(data);
        std::memcpy(&child_page_id, data + BPlusTreeInternalNode::HEADER_SIZE,
                   sizeof(page_id_t));

        // Check each key
        for (const auto& pair : pairs) {
            if (key < pair.key) {
                break;
            }
            child_page_id = pair.page_id;
        }

        buffer_pool_->unpinPage(current_page_id, false);
        current_page_id = child_page_id;
    }

    return nullptr;
}

Status BPlusTree::insertIntoLeaf(Page* leaf_page, int64_t key,
                                 const std::string& value) {
    // Read existing pairs
    auto pairs = readLeafPairs(leaf_page);

    // Insert in sorted order
    KeyValuePair new_pair(key, value);
    auto it = std::lower_bound(pairs.begin(), pairs.end(), new_pair,
        [](const KeyValuePair& a, const KeyValuePair& b) {
            return a.key < b.key;
        });

    pairs.insert(it, new_pair);

    // Write back
    writeLeafPairs(leaf_page, pairs);

    buffer_pool_->unpinPage(leaf_page->getPageId(), true);

    LOG_DEBUG("Inserted key " + std::to_string(key) + " into leaf page " +
              std::to_string(leaf_page->getPageId()));

    return Status::OK;
}

Status BPlusTree::splitLeafAndInsert(Page* old_leaf_page, int64_t key,
                                     const std::string& value) {
    // Read existing pairs
    auto pairs = readLeafPairs(old_leaf_page);

    // Add new pair
    KeyValuePair new_pair(key, value);
    pairs.push_back(new_pair);

    // Sort
    std::sort(pairs.begin(), pairs.end(),
        [](const KeyValuePair& a, const KeyValuePair& b) {
            return a.key < b.key;
        });

    // Split in half
    size_t mid = pairs.size() / 2;

    std::vector<KeyValuePair> left_pairs(pairs.begin(), pairs.begin() + mid);
    std::vector<KeyValuePair> right_pairs(pairs.begin() + mid, pairs.end());

    // Create new leaf page for right half
    page_id_t new_page_id;
    Page* new_leaf_page = buffer_pool_->newPage(&new_page_id);

    if (new_leaf_page == nullptr) {
        buffer_pool_->unpinPage(old_leaf_page->getPageId(), false);
        return Status::OUT_OF_MEMORY;
    }

    // Write pairs to both pages
    writeLeafPairs(old_leaf_page, left_pairs);
    writeLeafPairs(new_leaf_page, right_pairs);

    // Update next pointers
    BPlusTreeLeafNode* old_leaf = reinterpret_cast<BPlusTreeLeafNode*>(
        old_leaf_page->getDataArea());
    BPlusTreeLeafNode* new_leaf = reinterpret_cast<BPlusTreeLeafNode*>(
        new_leaf_page->getDataArea());

    new_leaf->next_leaf_page_id = old_leaf->next_leaf_page_id;
    old_leaf->next_leaf_page_id = new_page_id;

    // Get the first key of the right page
    int64_t split_key = right_pairs[0].key;

    // Insert into parent
    insertIntoParent(old_leaf_page, split_key, new_leaf_page);

    buffer_pool_->unpinPage(old_leaf_page->getPageId(), true);
    buffer_pool_->unpinPage(new_leaf_page->getPageId(), true);

    LOG_DEBUG("Split leaf page, split key: " + std::to_string(split_key));

    return Status::OK;
}

void BPlusTree::insertIntoParent(Page* left_page, int64_t key, Page* right_page) {
    // If left page is root, create new root
    BPlusTreeLeafNode* left_node = reinterpret_cast<BPlusTreeLeafNode*>(
        left_page->getDataArea());

    if (left_page->getPageId() == root_page_id_) {
        // Create new root
        page_id_t new_root_id;
        Page* new_root_page = buffer_pool_->newPage(&new_root_id);

        if (new_root_page == nullptr) {
            return;
        }

        // Initialize internal node
        char* data = new_root_page->getDataArea();
        BPlusTreeInternalNode* root_node = reinterpret_cast<BPlusTreeInternalNode*>(data);

        root_node->node_type = BPlusTreeNodeType::INTERNAL_NODE;
        root_node->num_keys = 1;
        root_node->parent_page_id = INVALID_PAGE_ID;

        // Write leftmost pointer
        std::memcpy(data + BPlusTreeInternalNode::HEADER_SIZE,
                   &left_page->getPageId(), sizeof(page_id_t));

        // Write key and right pointer
        size_t offset = BPlusTreeInternalNode::HEADER_SIZE + sizeof(page_id_t);
        std::memcpy(data + offset, &key, sizeof(int64_t));
        offset += sizeof(int64_t);
        std::memcpy(data + offset, &right_page->getPageId(), sizeof(page_id_t));

        // Update root
        root_page_id_ = new_root_id;

        buffer_pool_->unpinPage(new_root_page->getPageId(), true);

        LOG_DEBUG("Created new root page " + std::to_string(new_root_id));
    } else {
        // TODO: Insert into existing parent (may require splitting)
        LOG_WARN("Insert into existing parent not fully implemented");
    }
}

void BPlusTree::initializeTree() {
    // Create root as a leaf page
    page_id_t root_id;
    Page* root_page = buffer_pool_->newPage(&root_id);

    if (root_page == nullptr) {
        throw std::runtime_error("Failed to create root page");
    }

    // Initialize as leaf node
    char* data = root_page->getDataArea();
    BPlusTreeLeafNode* leaf_node = reinterpret_cast<BPlusTreeLeafNode*>(data);

    leaf_node->node_type = BPlusTreeNodeType::LEAF_NODE;
    leaf_node->num_pairs = 0;
    leaf_node->parent_page_id = INVALID_PAGE_ID;
    leaf_node->next_leaf_page_id = INVALID_PAGE_ID;

    root_page_id_ = root_id;

    buffer_pool_->unpinPage(root_id, true);

    LOG_INFO("Initialized B+ Tree with root page " + std::to_string(root_id));
}

std::vector<KeyValuePair> BPlusTree::readLeafPairs(Page* leaf_page) {
    std::vector<KeyValuePair> pairs;

    char* data = leaf_page->getDataArea();
    BPlusTreeLeafNode* leaf = reinterpret_cast<BPlusTreeLeafNode*>(data);

    size_t offset = BPlusTreeLeafNode::HEADER_SIZE;

    for (uint16_t i = 0; i < leaf->num_pairs; i++) {
        int64_t key;
        std::memcpy(&key, data + offset, sizeof(int64_t));
        offset += sizeof(int64_t);

        uint32_t value_len;
        std::memcpy(&value_len, data + offset, sizeof(uint32_t));
        offset += sizeof(uint32_t);

        std::string value(value_len, '\0');
        std::memcpy(&value[0], data + offset, value_len);
        offset += value_len;

        pairs.emplace_back(key, value);
    }

    return pairs;
}

void BPlusTree::writeLeafPairs(Page* leaf_page, const std::vector<KeyValuePair>& pairs) {
    char* data = leaf_page->getDataArea();
    BPlusTreeLeafNode* leaf = reinterpret_cast<BPlusTreeLeafNode*>(data);

    leaf->num_pairs = static_cast<uint16_t>(pairs.size());

    size_t offset = BPlusTreeLeafNode::HEADER_SIZE;

    for (const auto& pair : pairs) {
        std::memcpy(data + offset, &pair.key, sizeof(int64_t));
        offset += sizeof(int64_t);

        uint32_t value_len = static_cast<uint32_t>(pair.value.size());
        std::memcpy(data + offset, &value_len, sizeof(uint32_t));
        offset += sizeof(uint32_t);

        std::memcpy(data + offset, pair.value.data(), value_len);
        offset += value_len;
    }
}

std::vector<KeyPointerPair> BPlusTree::readInternalPairs(Page* internal_page) {
    std::vector<KeyPointerPair> pairs;

    char* data = internal_page->getDataArea();
    BPlusTreeInternalNode* internal = reinterpret_cast<BPlusTreeInternalNode*>(data);

    // Skip leftmost pointer
    size_t offset = BPlusTreeInternalNode::HEADER_SIZE + sizeof(page_id_t);

    for (uint16_t i = 0; i < internal->num_keys; i++) {
        int64_t key;
        page_id_t page_id;

        std::memcpy(&key, data + offset, sizeof(int64_t));
        offset += sizeof(int64_t);

        std::memcpy(&page_id, data + offset, sizeof(page_id_t));
        offset += sizeof(page_id_t);

        pairs.emplace_back(key, page_id);
    }

    return pairs;
}

void BPlusTree::writeInternalPairs(Page* internal_page,
                                   const std::vector<KeyPointerPair>& pairs,
                                   page_id_t leftmost_child) {
    char* data = internal_page->getDataArea();
    BPlusTreeInternalNode* internal = reinterpret_cast<BPlusTreeInternalNode*>(data);

    internal->num_keys = static_cast<uint16_t>(pairs.size());

    size_t offset = BPlusTreeInternalNode::HEADER_SIZE;

    // Write leftmost pointer
    std::memcpy(data + offset, &leftmost_child, sizeof(page_id_t));
    offset += sizeof(page_id_t);

    // Write key-pointer pairs
    for (const auto& pair : pairs) {
        std::memcpy(data + offset, &pair.key, sizeof(int64_t));
        offset += sizeof(int64_t);

        std::memcpy(data + offset, &pair.page_id, sizeof(page_id_t));
        offset += sizeof(page_id_t);
    }
}

} // namespace minidb
