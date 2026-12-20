#pragma once
#include <cstdint>
#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
namespace TileSim::Execution {
struct FragmentBufferOutput {
    std::string pool_id;
    uint64_t bytes = 0;
    std::vector<std::string> consumer_fragment_ids;
};
// Execution liveness only; capacity is declared by the device resource contract.
class FragmentBufferState {
  public:
    // Explicit data-only owner state; configuration is rebound by the verified Dense host.
    template<class A> void dense_archive(A &a) { a(capacities_,used_,peak_,leases_,consumers_); }

    explicit FragmentBufferState(std::map<std::string, uint64_t> capacities = {})
        : capacities_(std::move(capacities)) {}
    bool acquire(const std::string &producer, const std::vector<FragmentBufferOutput> &outputs) {
        std::map<std::string, uint64_t> needed;
        std::set<std::string> unique_pools;
        for (const auto &output : outputs) {
            const auto cap = capacities_.find(output.pool_id);
            if (cap == capacities_.end() || !output.bytes || output.bytes > cap->second ||
                output.consumer_fragment_ids.empty() ||
                !unique_pools.insert(output.pool_id).second ||
                leases_.count({producer, output.pool_id}))
                throw std::runtime_error("EXECUTION_BUFFER_OUTPUT_INVALID");
            needed[output.pool_id] = output.bytes;
            const std::set<std::string> consumers(output.consumer_fragment_ids.begin(),
                                                  output.consumer_fragment_ids.end());
            if (consumers.size() != output.consumer_fragment_ids.size() ||
                consumers.count(producer) || consumers.count(""))
                throw std::runtime_error("EXECUTION_BUFFER_CONSUMER_INVALID");
        }
        for (const auto &[pool, bytes] : needed)
            if (bytes > capacities_.at(pool) - used_[pool])
                return false;
        for (const auto &output : outputs) {
            const Key key{producer, output.pool_id};
            leases_.emplace(key, Lease{output.bytes,
                                       {output.consumer_fragment_ids.begin(),
                                        output.consumer_fragment_ids.end()}});
            for (const auto &consumer : output.consumer_fragment_ids)
                consumers_[consumer].push_back(key);
            used_[output.pool_id] += output.bytes;
            if (used_[output.pool_id] > peak_[output.pool_id])
                peak_[output.pool_id] = used_[output.pool_id];
        }
        return true;
    }
    bool complete_consumer(const std::string &consumer) {
        const auto found = consumers_.find(consumer);
        if (found == consumers_.end())
            return false;
        bool released = false;
        for (const auto &key : found->second) {
            auto &lease = leases_.at(key);
            if (!lease.consumers.erase(consumer))
                throw std::runtime_error("EXECUTION_BUFFER_COMPLETION_DUPLICATED");
            if (lease.consumers.empty()) {
                used_.at(key.second) -= lease.bytes;
                leases_.erase(key);
                released = true;
            }
        }
        consumers_.erase(found);
        return released;
    }
    uint64_t used(const std::string &pool) const {
        const auto i = used_.find(pool);
        return i == used_.end() ? 0 : i->second;
    }
    uint64_t peak(const std::string &pool) const {
        const auto i = peak_.find(pool);
        return i == peak_.end() ? 0 : i->second;
    }
    struct LeaseView { std::string producer,pool; uint64_t bytes; std::vector<std::string> consumers; };
    std::vector<LeaseView> live_leases() const {
        std::vector<LeaseView> out;for(const auto& [key,l]:leases_)out.push_back({key.first,key.second,l.bytes,{l.consumers.begin(),l.consumers.end()}});return out;
    }
    // Compare actual owned leases with the grant/completion facts, never reconstruct execution.
    void validate_snapshot(const std::map<std::string,uint64_t>& capacities,
                           const std::map<std::string,std::vector<FragmentBufferOutput>>& live,
                           const std::map<std::string,uint64_t>& peaks) const {
        const auto need=[](bool ok){if(!ok)throw std::runtime_error("TILELANG_JOINT_BUFFER_OWNER_MISMATCH");};
        need(capacities_==capacities);FragmentBufferState expected(capacities);
        for(const auto& [producer,outputs]:live)need(expected.acquire(producer,outputs));
        need(leases_.size()==expected.leases_.size());
        for(const auto& [key,lease]:leases_){const auto it=expected.leases_.find(key);need(it!=expected.leases_.end());need(it->second.bytes==lease.bytes && it->second.consumers==lease.consumers);}
        need(consumers_.size()==expected.consumers_.size());
        for(const auto& [consumer,leases]:consumers_){const auto it=expected.consumers_.find(consumer);need(it!=expected.consumers_.end());auto a=leases,b=it->second;std::sort(a.begin(),a.end());std::sort(b.begin(),b.end());need(a==b);}
        for(const auto& [pool,value]:used_){(void)value;need(capacities.count(pool));}
        for(const auto& [pool,value]:peak_){(void)value;need(capacities.count(pool));}
        for(const auto& [pool,capacity]:capacities){(void)capacity;const auto it=peaks.find(pool);need(used(pool)==expected.used(pool) && peak(pool)==(it==peaks.end()?0:it->second));}
    }
    bool empty() const {
        return leases_.empty() && consumers_.empty();
    }

  private:
    using Key = std::pair<std::string, std::string>;
    struct Lease {
        uint64_t bytes;
        std::set<std::string> consumers;
    };
    std::map<std::string, uint64_t> capacities_, used_, peak_;
    std::map<Key, Lease> leases_;
    std::map<std::string, std::vector<Key>> consumers_;
};
} // namespace TileSim::Execution
