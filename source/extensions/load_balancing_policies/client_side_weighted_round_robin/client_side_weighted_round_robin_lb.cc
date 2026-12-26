#include "source/extensions/load_balancing_policies/client_side_weighted_round_robin/client_side_weighted_round_robin_lb.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>

#include "envoy/common/exception.h"

#include "source/common/protobuf/utility.h"
#include "source/extensions/load_balancing_policies/common/load_balancer_impl.h"

#include "absl/status/status.h"

namespace Envoy {
namespace Upstream {

namespace {

RoundRobinConfig getRoundRobinConfig(const CommonLbConfig& common_config,
                                     const RoundRobinConfig& override_config) {
  TypedRoundRobinLbConfig round_robin_config(common_config, Upstream::LegacyRoundRobinLbProto());
  if (override_config.has_slow_start_config()) {
    *round_robin_config.lb_config_.mutable_slow_start_config() =
        override_config.slow_start_config();
  }
  return round_robin_config.lb_config_;
}

} // namespace

ClientSideWeightedRoundRobinLbConfig::ClientSideWeightedRoundRobinLbConfig(
    const ClientSideWeightedRoundRobinLbProto& lb_proto, Event::Dispatcher& main_thread_dispatcher,
    ThreadLocal::SlotAllocator& tls_slot_allocator)
    : main_thread_dispatcher_(main_thread_dispatcher), tls_slot_allocator_(tls_slot_allocator) {
  ENVOY_LOG_MISC(trace, "ClientSideWeightedRoundRobinLbConfig config {}", lb_proto.DebugString());
  metric_names_for_computing_utilization =
      std::vector<std::string>(lb_proto.metric_names_for_computing_utilization().begin(),
                               lb_proto.metric_names_for_computing_utilization().end());
  error_utilization_penalty = lb_proto.error_utilization_penalty().value();
  blackout_period =
      std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(lb_proto, blackout_period, 10000));
  weight_expiration_period = std::chrono::milliseconds(
      PROTOBUF_GET_MS_OR_DEFAULT(lb_proto, weight_expiration_period, 180000));
  weight_update_period =
      std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(lb_proto, weight_update_period, 1000));

  enable_oob_load_report = lb_proto.enable_oob_load_report().value();
  oob_manager_config.reporting_period = std::chrono::milliseconds(PROTOBUF_GET_MS_OR_DEFAULT(
      lb_proto, oob_reporting_period,
      Extensions::LoadBalancingPolicies::Common::kDefaultOobReportingPeriodMs));
  if (lb_proto.has_oob_reporting_config()) {
    Extensions::LoadBalancingPolicies::Common::applyOrcaOobConnectionOverrides(
        lb_proto.oob_reporting_config(), oob_manager_config);
  }

  if (lb_proto.has_slow_start_config()) {
    *round_robin_overrides_.mutable_slow_start_config() = lb_proto.slow_start_config();
  }
}

ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLb::WorkerLocalLb(
    const PrioritySet& priority_set, const PrioritySet* local_priority_set, ClusterLbStats& stats,
    Runtime::Loader& runtime, Random::RandomGenerator& random, const CommonLbConfig& common_config,
    const RoundRobinConfig& round_robin_config, TimeSource& time_source,
    OptRef<ThreadLocalShim> tls_shim, bool for_subset)
    : RoundRobinLoadBalancer(priority_set, local_priority_set, stats, runtime, random,
                             PROTOBUF_PERCENT_TO_ROUNDED_INTEGER_OR_DEFAULT(
                                 common_config, healthy_panic_threshold, 100, 50),
                             getRoundRobinConfig(common_config, round_robin_config), time_source,
                             DeferInitialization{}),
      for_subset_(for_subset) {
  initialize();
  if (tls_shim.has_value()) {
    apply_weights_cb_handle_ = tls_shim->apply_weights_cb_helper_.add([this]() {
      for (const HostSetPtr& host_set : priority_set_.hostSetsPerPriority()) {
        if (host_set != nullptr && (!for_subset_ || updateSubsetWeights(*host_set))) {
          EdfLoadBalancerBase::refresh(host_set->priority());
        }
      }
    });
  }
}

void ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLb::refresh(uint32_t priority) {
  const auto& host_sets = priority_set_.hostSetsPerPriority();
  if (priority >= host_sets.size() || host_sets[priority] == nullptr) {
    return;
  }
  if (for_subset_) {
    updateSubsetWeights(*host_sets[priority]);
  }
  EdfLoadBalancerBase::refresh(priority);
}

bool ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLb::updateSubsetWeights(
    const HostSet& host_set) {
  const auto& hosts = host_set.hosts();
  EffectiveWeights effective_weights;
  effective_weights.reserve(hosts.size());
  std::vector<uint32_t> reported_weights;
  reported_weights.reserve(hosts.size());
  for (const auto& host : hosts) {
    const auto data = host->typedLbPolicyData<OrcaHostLbPolicyData>();
    if (const auto weight = data.has_value() ? data->validWeight() : std::nullopt) {
      reported_weights.push_back(*weight);
      effective_weights.emplace(host.get(), std::max(1U, *weight));
    }
  }
  if (effective_weights.size() != hosts.size()) {
    const uint32_t default_weight = std::max(1U, OrcaWeightManager::medianWeight(reported_weights));
    for (const auto& host : hosts) {
      effective_weights.try_emplace(host.get(), default_weight);
    }
  }

  const uint32_t priority = host_set.priority();
  if (subset_weights_.size() <= priority) {
    subset_weights_.resize(priority + 1);
  }
  auto& previous_weights = subset_weights_[priority];
  if (effective_weights == previous_weights) {
    return false;
  }
  previous_weights = std::move(effective_weights);
  return true;
}

uint32_t
ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLb::baseHostWeight(const Host& host,
                                                                        uint32_t priority) const {
  if (!for_subset_) {
    return host.weight();
  }
  if (priority < subset_weights_.size()) {
    const auto& weights = subset_weights_[priority];
    const auto it = weights.find(&host);
    if (it != weights.end()) {
      return it->second;
    }
  }
  IS_ENVOY_BUG("missing effective ORCA weight for a subset host");
  return 1U;
}

Upstream::LoadBalancerPtr ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLbFactory::create(
    Upstream::LoadBalancerParams params) {
  return createWithCommonLbConfig(cluster_info_.lbConfig(), params);
}

Upstream::LoadBalancerPtr
ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLbFactory::createWithCommonLbConfig(
    const CommonLbConfig& common_lb_config, Upstream::LoadBalancerParams params) {
  return std::make_unique<Upstream::ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLb>(
      params.priority_set, params.local_priority_set, cluster_info_.lbStats(), runtime_, random_,
      common_lb_config, round_robin_config_, time_source_, tls_->get(), for_subset_);
}

void ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLbFactory::applyWeightsToAllWorkers() {
  tls_->runOnAllThreads([](OptRef<ThreadLocalShim> tls_shim) -> void {
    if (tls_shim.has_value()) {
      tls_shim->apply_weights_cb_helper_.runCallbacks();
    }
  });
}

ClientSideWeightedRoundRobinLoadBalancer::ClientSideWeightedRoundRobinLoadBalancer(
    OptRef<const Upstream::LoadBalancerConfig> lb_config, const Upstream::ClusterInfo& cluster_info,
    const Upstream::PrioritySet& priority_set, Runtime::Loader& runtime,
    Envoy::Random::RandomGenerator& random, TimeSource& time_source, bool for_subset) {

  const auto* typed_lb_config =
      dynamic_cast<const ClientSideWeightedRoundRobinLbConfig*>(lb_config.ptr());
  ASSERT(typed_lb_config != nullptr);
  factory_ = std::make_shared<WorkerLocalLbFactory>(
      cluster_info, runtime, random, time_source, typed_lb_config->tls_slot_allocator_,
      typed_lb_config->round_robin_overrides_, for_subset);

  // Build OrcaWeightManagerConfig from the typed lb config.
  Extensions::LoadBalancingPolicies::Common::OrcaWeightManagerConfig orca_config{
      typed_lb_config->metric_names_for_computing_utilization,
      typed_lb_config->error_utilization_penalty,
      typed_lb_config->blackout_period,
      typed_lb_config->weight_expiration_period,
      typed_lb_config->weight_update_period,
  };
  orca_weight_manager_ = std::make_unique<OrcaWeightManager>(
      orca_config, priority_set, time_source, typed_lb_config->main_thread_dispatcher_,
      [factory = factory_]() { factory->applyWeightsToAllWorkers(); });

  // Init order relies on PrioritySetImpl::updateHosts() firing priority callbacks
  // (OrcaWeightManager attaches OrcaHostLbPolicyData) before member callbacks (OrcaOobManager
  // opens the session), so the data is in place before the first OOB report.
  if (typed_lb_config->enable_oob_load_report) {
    orca_oob_manager_ =
        std::make_unique<Extensions::LoadBalancingPolicies::Common::ProdOrcaOobManager>(
            typed_lb_config->oob_manager_config, priority_set,
            typed_lb_config->main_thread_dispatcher_, random, cluster_info.statsScope());
  }
}

absl::Status ClientSideWeightedRoundRobinLoadBalancer::initialize() {
  RETURN_IF_NOT_OK(orca_weight_manager_->initialize());
  if (orca_oob_manager_ != nullptr) {
    RETURN_IF_NOT_OK(orca_oob_manager_->initialize());
  }
  return absl::OkStatus();
}

} // namespace Upstream
} // namespace Envoy
