#include "source/extensions/load_balancing_policies/wrr_locality/wrr_locality_lb.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace WrrLocality {

WrrLocalityLoadBalancer::WrrLocalityLoadBalancer(
    const Upstream::ClusterInfo& cluster_info,
    Upstream::ThreadAwareLoadBalancerPtr endpoint_picking_policy)
    : endpoint_picking_policy_(std::move(endpoint_picking_policy)) {
  ASSERT(endpoint_picking_policy_ != nullptr);
  factory_ =
      std::make_shared<WorkerLocalLbFactory>(cluster_info, endpoint_picking_policy_->factory());
}

Upstream::LoadBalancerPtr
WrrLocalityLoadBalancer::WorkerLocalLbFactory::create(Upstream::LoadBalancerParams params) {
  // Ensure that the endpoint picking policy is a ClientSideWeightedRoundRobinLoadBalancer.
  auto* client_side_weighted_round_robin_factory = dynamic_cast<
      ::Envoy::Upstream::ClientSideWeightedRoundRobinLoadBalancer::WorkerLocalLbFactory*>(
      endpoint_picking_policy_factory_.get());
  if (client_side_weighted_round_robin_factory == nullptr) {
    return nullptr;
  }
  // Tell the worker local LB to use locality weights.
  auto lb_config = cluster_info_.lbConfig();
  lb_config.mutable_locality_weighted_lb_config();
  return client_side_weighted_round_robin_factory->createWithCommonLbConfig(lb_config, params);
}

} // namespace WrrLocality
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
