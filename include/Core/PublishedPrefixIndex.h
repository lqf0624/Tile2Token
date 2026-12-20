#ifndef TILESIM_CORE_PUBLISHED_PREFIX_INDEX_H
#define TILESIM_CORE_PUBLISHED_PREFIX_INDEX_H
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>
namespace TileSim::Core {
// Logical token identity only; physical readiness remains owned by KV Cache.
class PublishedPrefixIndex {
  public:
    template<class A> void dense_archive(A& a) { a(nodes_,published_); }
    struct Match {
        std::string source_id;
        uint64_t tokens = 0;
    };
    void publish(const std::string &id, const std::vector<uint64_t> &tokens) {
        if (!published_.insert(id).second)
            return;
        size_t node = 0;
        for (const auto token : tokens) {
            auto found = nodes_[node].children.find(token);
            size_t next;
            if (found == nodes_[node].children.end()) {
                next = nodes_.size();
                nodes_[node].children.emplace(token, next);
                nodes_.emplace_back();
            } else
                next = found->second;
            node = next;
            nodes_[node].sources.insert(id);
        }
    }
    Match longest(const std::vector<uint64_t> &tokens, uint64_t limit,
                  const std::function<uint64_t(const std::string &)> &ready_tokens) const {
        std::vector<size_t> path;
        size_t node = 0;
        for (size_t i = 0; i < tokens.size() && i < limit; ++i) {
            const auto found = nodes_[node].children.find(tokens[i]);
            if (found == nodes_[node].children.end())
                break;
            node = found->second;
            path.push_back(node);
        }
        Match best;
        std::set<std::string> inspected;
        for (size_t depth = path.size(); depth > 0 && depth >= best.tokens; --depth) {
            for (const auto &id : nodes_[path[depth - 1]].sources) {
                if (!inspected.insert(id).second)
                    continue;
                const auto count = std::min<uint64_t>(depth, ready_tokens(id));
                if (count > best.tokens || (count && count == best.tokens && id < best.source_id))
                    best = {id, count};
            }
        }
        return best;
    }

  private:
    struct Node {
        std::map<uint64_t, size_t> children;
        std::set<std::string> sources;
    };
    std::vector<Node> nodes_{1};
    std::set<std::string> published_;
};
} // namespace TileSim::Core
#endif
