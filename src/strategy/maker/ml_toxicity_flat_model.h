// The R3 prerequisite: a replay-only loader for an external flat-tree model bundle.
//
// `ml_toxicity_model.h` is the frozen v1 model: the freeze exporter generates its node arrays into the source and the
// compiler turns them into `.rodata`, so changing the model is a rebuild. That is the right shape for one frozen read
// and the wrong shape for the ML toxicity v2 line's rolling walk-forward, whose model for the next fold is a retrain
// whose output must not need a C++ build. This header is the separate path: at initialisation `FlatModel::load` reads
// several folds' trees and the per-instrument frozen tau_i into flat fixed-length arrays, and the scoring path is
// integer index jumps over those arrays with no allocation. It is a new header rather than an edit to the frozen one
// because the frozen model's own evidence path must not gain a file-reading branch: v1 stays byte-for-byte the model a
// recorded run scored, and a bundle file that is missing or corrupt is this loader's error, not v1's.
//
// The bundle (v1, little-endian) is written by `research/okx_execution/ml_toxicity_flat_export.py`:
//
//   header   64 B  magic "TQFLAT01", version 1, feature_count 17, symbol_count, fold_count,
//                  tree_count_bid, tree_count_ask, node_count_bid, node_count_ask,
//                  init_raw_bid, init_raw_ask, 8 B zero padding
//   folds    n x 32 B  start_ms, end_ms (half-open [start, end)), tree_begin/end_bid, tree_begin/end_ask
//   taus     n_fold x n_symbol x 16 B  two doubles per (fold, symbol), fold-major then symbol-major:
//                  offset = ((fold * symbol_count) + symbol_index) * 2 + side, side 0 = bid, 1 = ask
//   symbols  n x 40 B  name[40] NUL-padded only (the tau is per fold, so it is not a symbol property)
//   trees    (tree_count_bid + tree_count_ask) x u32  bid roots first, then ask roots; each is the ABSOLUTE node index
//   nodes    (node_count_bid + node_count_ask) x 32 B  bid nodes first, then ask nodes:
//                  i32 feature (-1 leaf), i32 left, i32 right, i32 reserved (0), double threshold, double leaf
//
// The tau is per rolling fold, not per instrument: each fold is its own retrain round whose threshold was frozen for
// that round's forward window, so one bundle carries fold_count x symbol_count x 2 thresholds. The loader validates
// every one as finite and in (0, 1), which is what the strategy's `p > tau` comparison can assume.
//
// A node record is 32 bytes: four i32 (16 B) plus two doubles (16 B). The brief's item count says 24, which cannot hold
// four i32 and two doubles; the field list is the format that both this loader and the exporter write and read.
//
// The folds are ordered and their windows are disjoint, which is what `fold_for_ts`'s binary search relies on; the
// loader rejects a window with start >= end but does not re-sort the table, because a bundle whose folds overlap is a
// writer's defect the exporter catches by construction (its folds are contiguous date windows). The node and tree
// arrays are flat `std::vector`s: the resize happens once in `load`, and the scoring path only dereferences the cached
// pointers into them.
#pragma once

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace toyquant::ml_toxicity {

namespace detail {

// Bytes are decoded explicitly so the format's little-endian promise does not depend on the host's byte order. A double
// is rebuilt from its 64-bit word by memcpy, which assumes IEEE-754; every target this repository builds is.
inline std::uint32_t load_u32(const unsigned char* bytes)
{
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

inline std::uint64_t load_u64(const unsigned char* bytes)
{
    return static_cast<std::uint64_t>(load_u32(bytes)) |
           (static_cast<std::uint64_t>(load_u32(bytes + 4)) << 32);
}

inline std::int32_t load_i32(const unsigned char* bytes)
{
    return static_cast<std::int32_t>(load_u32(bytes));
}

inline double load_f64(const unsigned char* bytes)
{
    const std::uint64_t word = load_u64(bytes);
    double value = 0.0;
    std::memcpy(&value, &word, sizeof(value));
    return value;
}

}  // namespace detail

class FlatModel
{
public:
    static constexpr int kFeatureCount = 17;

    // Reads and validates the whole bundle, allocating the flat arrays once. On failure the model stays unloaded and
    // `error` names the file and the offending field or index -- a missing or corrupt input is an error that names it.
    bool load(const std::string& path, std::string& error);

    bool loaded() const { return loaded_; }
    int feature_count() const { return loaded_ ? feature_count_ : 0; }
    int fold_count() const { return loaded_ ? static_cast<int>(folds_.size()) : 0; }

    // The fold whose half-open window [start_ms, end_ms) holds the timestamp, or -1. Integer comparisons only, over the
    // ordered fold table. A timestamp on a window's end belongs to the next fold, which is what half-open means here.
    int fold_for_ts(std::uint64_t ts_ms) const;

    // The exact NUL-terminated name's row in the symbol table, or -1. The symbol lookup is not hot (it is read once per
    // instrument and fold), so it is a linear scan over the names rather than a second sorted index.
    int symbol_index(std::string_view symbol) const;

    // Side 0 = bid, 1 = ask: the threshold frozen for that fold's forward window for that instrument. -1.0 for an
    // invalid fold, symbol index, or side.
    double tau(int fold, int symbol_index, int side) const;

    // Side 0 = bid, 1 = ask. The hot path: no allocation, no recursion, integer index jumps. -1.0 for an invalid fold,
    // side, or an unloaded model.
    double probability(int fold, int side, const double* x) const;

private:
    struct Node
    {
        std::int32_t feature;  // -1 for a leaf
        std::int32_t left;     // absolute node index when feature >= 0, else -1
        std::int32_t right;    // absolute node index when feature >= 0, else -1
        std::int32_t reserved;  // written as 0; ignored on read
        double threshold;       // x[feature] <= threshold -> left (LightGBM's default decision type)
        double leaf;            // reached only when feature == -1
    };

    struct Fold
    {
        std::uint64_t start_ms;
        std::uint64_t end_ms;
        std::uint32_t tree_begin_bid;
        std::uint32_t tree_end_bid;
        std::uint32_t tree_begin_ask;
        std::uint32_t tree_end_ask;
    };

    struct Symbol
    {
        char name[40];  // NUL-padded, no other field: tau is a property of the (fold, symbol) pair
    };

    static_assert(sizeof(Node) == 32, "the bundle's node record is 32 bytes");
    static_assert(sizeof(Fold) == 32, "the bundle's fold record is 32 bytes");
    static_assert(sizeof(Symbol) == 40, "the bundle's symbol record is 40 bytes");

    std::vector<Node> bid_nodes_;
    std::vector<Node> ask_nodes_;
    std::vector<std::uint32_t> bid_tree_roots_;
    std::vector<std::uint32_t> ask_tree_roots_;
    std::vector<Fold> folds_;
    // (fold, symbol, side) -> double, fold-major: ((fold * symbol_count_) + symbol_index) * 2 + side.
    std::vector<double> taus_;
    std::vector<Symbol> symbols_;
    // The scoring path reads these instead of re-entering the vectors, so a walk is integer indexing only.
    const Node* bid_nodes_ptr_ = nullptr;
    const Node* ask_nodes_ptr_ = nullptr;
    const std::uint32_t* bid_tree_roots_ptr_ = nullptr;
    const std::uint32_t* ask_tree_roots_ptr_ = nullptr;
    double init_raw_[2] = {0.0, 0.0};
    int feature_count_ = 0;
    int symbol_count_ = 0;
    bool loaded_ = false;
};

inline bool FlatModel::load(const std::string& path, std::string& error)
{
    // A failed reload must not leave the previous bundle's pointers reachable: unload first, load on success.
    loaded_ = false;
    feature_count_ = 0;
    bid_nodes_.clear();
    ask_nodes_.clear();
    bid_tree_roots_.clear();
    ask_tree_roots_.clear();
    folds_.clear();
    taus_.clear();
    symbols_.clear();
    bid_nodes_ptr_ = nullptr;
    ask_nodes_ptr_ = nullptr;
    bid_tree_roots_ptr_ = nullptr;
    ask_tree_roots_ptr_ = nullptr;
    error.clear();

    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        error = path + ": cannot open (" + std::strerror(errno) + ")";
        return false;
    }
    if (std::fseek(file, 0, SEEK_END) != 0)
    {
        std::fclose(file);
        error = path + ": cannot seek to the end";
        return false;
    }
    const long file_size = std::ftell(file);
    std::rewind(file);
    if (file_size < 0)
    {
        std::fclose(file);
        error = path + ": cannot measure the file";
        return false;
    }
    std::vector<unsigned char> bytes(static_cast<std::size_t>(file_size));
    const std::size_t read = std::fread(bytes.data(), 1, bytes.size(), file);
    std::fclose(file);
    if (read != bytes.size())
    {
        error = path + ": short read (" + std::to_string(read) + " of " + std::to_string(bytes.size()) + " bytes)";
        return false;
    }

    if (bytes.size() < 64)
    {
        error = path + ": file is " + std::to_string(bytes.size()) + " bytes, the header needs 64";
        return false;
    }
    if (std::memcmp(bytes.data(), "TQFLAT01", 8) != 0)
    {
        error = path + ": header magic is not TQFLAT01";
        return false;
    }
    const std::uint32_t version = detail::load_u32(bytes.data() + 8);
    if (version != 1)
    {
        error = path + ": version " + std::to_string(version) + " is not 1";
        return false;
    }
    const std::uint32_t feature_count = detail::load_u32(bytes.data() + 12);
    if (feature_count != static_cast<std::uint32_t>(kFeatureCount))
    {
        error = path + ": feature_count " + std::to_string(feature_count) + " is not 17";
        return false;
    }
    const std::uint32_t symbol_count = detail::load_u32(bytes.data() + 16);
    const std::uint32_t fold_count = detail::load_u32(bytes.data() + 20);
    const std::uint32_t tree_count_bid = detail::load_u32(bytes.data() + 24);
    const std::uint32_t tree_count_ask = detail::load_u32(bytes.data() + 28);
    const std::uint32_t node_count_bid = detail::load_u32(bytes.data() + 32);
    const std::uint32_t node_count_ask = detail::load_u32(bytes.data() + 36);
    const double init_raw_bid = detail::load_f64(bytes.data() + 40);
    const double init_raw_ask = detail::load_f64(bytes.data() + 48);

    // The size is derived from the header and compared whole, so every table read below has its bytes and a truncated
    // or over-long file fails here rather than at a half-filled table.
    const std::uint64_t expected_size =
        64ull + static_cast<std::uint64_t>(fold_count) * 32 +
        static_cast<std::uint64_t>(fold_count) * symbol_count * 16 + static_cast<std::uint64_t>(symbol_count) * 40 +
        (static_cast<std::uint64_t>(tree_count_bid) + tree_count_ask) * 4 +
        (static_cast<std::uint64_t>(node_count_bid) + node_count_ask) * 32;
    if (bytes.size() != expected_size)
    {
        error = path + ": file size " + std::to_string(bytes.size()) + " does not match the header's " +
                std::to_string(expected_size);
        return false;
    }

    const unsigned char* cursor = bytes.data() + 64;
    folds_.resize(fold_count);
    for (std::uint32_t i = 0; i < fold_count; ++i, cursor += 32)
    {
        Fold& fold = folds_[i];
        fold.start_ms = detail::load_u64(cursor);
        fold.end_ms = detail::load_u64(cursor + 8);
        fold.tree_begin_bid = detail::load_u32(cursor + 16);
        fold.tree_end_bid = detail::load_u32(cursor + 20);
        fold.tree_begin_ask = detail::load_u32(cursor + 24);
        fold.tree_end_ask = detail::load_u32(cursor + 28);
        if (fold.start_ms >= fold.end_ms)
        {
            error = path + ": fold table [" + std::to_string(i) + "]: start_ms " + std::to_string(fold.start_ms) +
                    " is not before end_ms " + std::to_string(fold.end_ms);
            return false;
        }
        if (fold.tree_begin_bid > fold.tree_end_bid || fold.tree_end_bid > tree_count_bid)
        {
            error = path + ": fold table [" + std::to_string(i) + "]: bid tree range [" +
                    std::to_string(fold.tree_begin_bid) + ", " + std::to_string(fold.tree_end_bid) + ") exceeds " +
                    std::to_string(tree_count_bid) + " bid trees";
            return false;
        }
        if (fold.tree_begin_ask > fold.tree_end_ask || fold.tree_end_ask > tree_count_ask)
        {
            error = path + ": fold table [" + std::to_string(i) + "]: ask tree range [" +
                    std::to_string(fold.tree_begin_ask) + ", " + std::to_string(fold.tree_end_ask) + ") exceeds " +
                    std::to_string(tree_count_ask) + " ask trees";
            return false;
        }
    }

    // The tau table comes before the symbol table, because a tau names a (fold, symbol) pair and the symbols only
    // supply the names; the row order is fold-major so a fold's whole threshold vector is contiguous.
    taus_.resize(static_cast<std::size_t>(fold_count) * symbol_count * 2);
    for (std::uint32_t fold = 0; fold < fold_count; ++fold)
    {
        for (std::uint32_t symbol = 0; symbol < symbol_count; ++symbol)
        {
            for (int side = 0; side < 2; ++side, cursor += 8)
            {
                const double value = detail::load_f64(cursor);
                taus_[(static_cast<std::size_t>(fold) * symbol_count + symbol) * 2 + static_cast<std::size_t>(side)] =
                    value;
                if (!std::isfinite(value) || value <= 0.0 || value >= 1.0)
                {
                    error = path + ": tau table [" + std::to_string(fold) + "][" + std::to_string(symbol) + "]: " +
                            (side == 0 ? "bid" : "ask") + " tau " + std::to_string(value) +
                            " is not a finite probability in (0, 1)";
                    return false;
                }
            }
        }
    }

    symbols_.resize(symbol_count);
    for (std::uint32_t i = 0; i < symbol_count; ++i, cursor += 40)
    {
        Symbol& symbol = symbols_[i];
        std::memcpy(symbol.name, cursor, sizeof(symbol.name));
        bool terminated = false;
        for (char character : symbol.name)
        {
            if (character == '\0')
            {
                terminated = true;
                break;
            }
        }
        if (!terminated)
        {
            error = path + ": symbol table [" + std::to_string(i) + "]: name is not NUL-terminated in char[40]";
            return false;
        }
    }

    bid_tree_roots_.resize(tree_count_bid);
    for (std::uint32_t i = 0; i < tree_count_bid; ++i, cursor += 4)
    {
        bid_tree_roots_[i] = detail::load_u32(cursor);
        if (bid_tree_roots_[i] >= node_count_bid)
        {
            error = path + ": tree table [" + std::to_string(i) + "]: bid root " +
                    std::to_string(bid_tree_roots_[i]) + " is outside " + std::to_string(node_count_bid) + " bid nodes";
            return false;
        }
    }
    ask_tree_roots_.resize(tree_count_ask);
    for (std::uint32_t i = 0; i < tree_count_ask; ++i, cursor += 4)
    {
        ask_tree_roots_[i] = detail::load_u32(cursor);
        if (ask_tree_roots_[i] >= node_count_ask)
        {
            error = path + ": tree table [" + std::to_string(tree_count_bid + i) + "]: ask root " +
                    std::to_string(ask_tree_roots_[i]) + " is outside " + std::to_string(node_count_ask) + " ask nodes";
            return false;
        }
    }

    bid_nodes_.resize(node_count_bid);
    ask_nodes_.resize(node_count_ask);
    for (std::uint32_t i = 0; i < node_count_bid + node_count_ask; ++i, cursor += 32)
    {
        const bool bid = i < node_count_bid;
        const std::uint32_t local = bid ? i : i - node_count_bid;
        const std::uint32_t node_count_side = bid ? node_count_bid : node_count_ask;
        Node& node = bid ? bid_nodes_[local] : ask_nodes_[local];
        node.feature = detail::load_i32(cursor);
        node.left = detail::load_i32(cursor + 4);
        node.right = detail::load_i32(cursor + 8);
        node.reserved = detail::load_i32(cursor + 12);  // written 0; ignored on read
        node.threshold = detail::load_f64(cursor + 16);
        node.leaf = detail::load_f64(cursor + 24);
        if (node.feature < -1 || node.feature >= static_cast<std::int32_t>(feature_count))
        {
            error = path + ": node table [" + std::to_string(i) + "]: feature " + std::to_string(node.feature) +
                    " is outside [-1, 17)";
            return false;
        }
        if (node.feature < 0)
        {
            if (node.left != -1 || node.right != -1)
            {
                error = path + ": node table [" + std::to_string(i) + "]: leaf node carries left " +
                        std::to_string(node.left) + " and right " + std::to_string(node.right) + ", expected -1 and -1";
                return false;
            }
            continue;
        }
        if (node.left < 0 || node.left >= static_cast<std::int32_t>(node_count_side) || node.right < 0 ||
            node.right >= static_cast<std::int32_t>(node_count_side))
        {
            error = path + ": node table [" + std::to_string(i) + "]: children (" + std::to_string(node.left) + ", " +
                    std::to_string(node.right) + ") are outside " + std::to_string(node_count_side) + " " +
                    (bid ? "bid" : "ask") + " nodes";
            return false;
        }
        // The writer numbers the nodes in pre-order, so both children come after the parent. The walk's termination
        // is that strictly increasing index: a corrupt bundle whose children pointed backwards could otherwise cycle
        // forever inside the scoring path. The exporter's `add` builds exactly this order; a bundle that does not is
        // a writer's defect and is rejected here rather than hanging a replay.
        if (node.left <= static_cast<std::int32_t>(local) || node.right <= static_cast<std::int32_t>(local))
        {
            error = path + ": node table [" + std::to_string(i) + "]: children (" + std::to_string(node.left) + ", " +
                    std::to_string(node.right) + ") do not come after the parent, the pre-order numbering the walk "
                    "relies on";
            return false;
        }
    }

    feature_count_ = static_cast<int>(feature_count);
    symbol_count_ = static_cast<int>(symbol_count);
    init_raw_[0] = init_raw_bid;
    init_raw_[1] = init_raw_ask;
    bid_nodes_ptr_ = bid_nodes_.data();
    ask_nodes_ptr_ = ask_nodes_.data();
    bid_tree_roots_ptr_ = bid_tree_roots_.data();
    ask_tree_roots_ptr_ = ask_tree_roots_.data();
    loaded_ = true;
    return true;
}

inline int FlatModel::fold_for_ts(std::uint64_t ts_ms) const
{
    if (!loaded_) return -1;
    int low = 0;
    int high = static_cast<int>(folds_.size());
    while (low < high)
    {
        const int middle = low + (high - low) / 2;
        const Fold& fold = folds_[middle];
        if (ts_ms < fold.start_ms)
            high = middle;
        else if (ts_ms >= fold.end_ms)
            low = middle + 1;
        else
            return middle;
    }
    return -1;
}

inline int FlatModel::symbol_index(std::string_view symbol) const
{
    if (!loaded_) return -1;
    for (std::size_t i = 0; i < symbols_.size(); ++i)
    {
        const char* name = symbols_[i].name;
        std::size_t length = 0;
        while (length < sizeof(symbols_[i].name) && name[length] != '\0') ++length;
        if (symbol.size() == length && std::string_view(name, length) == symbol) return static_cast<int>(i);
    }
    return -1;
}

inline double FlatModel::tau(int fold, int symbol_index, int side) const
{
    if (!loaded_ || fold < 0 || fold >= static_cast<int>(folds_.size()) || symbol_index < 0 ||
        symbol_index >= symbol_count_ || (side != 0 && side != 1))
        return -1.0;
    return taus_[(static_cast<std::size_t>(fold) * static_cast<std::size_t>(symbol_count_) +
                  static_cast<std::size_t>(symbol_index)) *
                     2 +
                 static_cast<std::size_t>(side)];
}

inline double FlatModel::probability(int fold, int side, const double* x) const
{
    if (!loaded_ || x == nullptr || fold < 0 || fold >= static_cast<int>(folds_.size()) || (side != 0 && side != 1))
        return -1.0;
    const Fold& fold_row = folds_[static_cast<std::size_t>(fold)];
    const bool ask = side == 1;
    const std::uint32_t begin = ask ? fold_row.tree_begin_ask : fold_row.tree_begin_bid;
    const std::uint32_t end = ask ? fold_row.tree_end_ask : fold_row.tree_end_bid;
    const Node* nodes = ask ? ask_nodes_ptr_ : bid_nodes_ptr_;
    const std::uint32_t* roots = ask ? ask_tree_roots_ptr_ : bid_tree_roots_ptr_;
    double raw = init_raw_[side];
    for (std::uint32_t tree = begin; tree < end; ++tree)
    {
        int index = static_cast<int>(roots[tree]);
        while (nodes[index].feature >= 0)
        {
            const Node& node = nodes[index];
            index = x[node.feature] <= node.threshold ? node.left : node.right;
        }
        raw += nodes[index].leaf;
    }
    return 1.0 / (1.0 + std::exp(-raw));
}

}  // namespace toyquant::ml_toxicity
