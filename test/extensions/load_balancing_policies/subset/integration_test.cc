#include <chrono>
#include <cstdint>
#include <vector>

#include "envoy/config/endpoint/v3/endpoint_components.pb.h"
#include "envoy/extensions/load_balancing_policies/subset/v3/subset.pb.h"

#include "source/common/common/base64.h"
#include "source/common/http/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/extensions/load_balancing_policies/random/config.h"

#include "test/integration/http_integration.h"
#include "test/test_common/simulated_time_system.h"

#include "gtest/gtest.h"
#include "xds/data/orca/v3/orca_load_report.pb.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace Subset {
namespace {

class SubsetIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                              public Event::TestUsingSimulatedTime,
                              public HttpIntegrationTest {
public:
  SubsetIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {
    setUpstreamCount(3);

    // Add the header to metadata filter to help set the metadata for subset load balancer.
    config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.header_to_metadata
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.header_to_metadata.v3.Config
      request_rules:
      - header: "version"
        on_header_present:
          metadata_namespace: "envoy.lb"
          key: "version"
    )EOF");
  }

  void initializeConfig(bool legacy_api = false, bool orca = false) {

    // Update endpoints of default cluster `cluster_0` to 3 different fake upstreams.
    config_helper_.addConfigModifier(
        [legacy_api](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
          auto* cluster_0 = bootstrap.mutable_static_resources()->mutable_clusters()->Mutable(0);
          ASSERT(cluster_0->name() == "cluster_0");
          auto* endpoint = cluster_0->mutable_load_assignment()->mutable_endpoints()->Mutable(0);

          constexpr absl::string_view endpoints_yaml = R"EOF(
          lb_endpoints:
          - endpoint:
              address:
                socket_address:
                  address: {}
                  port_value: 0
            metadata:
              filter_metadata:
                envoy.lb:
                  version: v1
                  stage: canary
          - endpoint:
              address:
                socket_address:
                  address: {}
                  port_value: 0
            metadata:
              filter_metadata:
                envoy.lb:
                  version: v2
                  stage: canary
          - endpoint:
              address:
                socket_address:
                  address: {}
                  port_value: 0
            metadata:
              filter_metadata:
                envoy.lb:
                  version: v3
          )EOF";

          const std::string local_address = Network::Test::getLoopbackAddressString(GetParam());
          TestUtility::loadFromYaml(
              fmt::format(endpoints_yaml, local_address, local_address, local_address), *endpoint);

          // If legacy API is used, set the LB policy by the old way.
          if (legacy_api) {
            // Set the inner LB policy of the subset LB policy to RANDOM.
            cluster_0->set_lb_policy(envoy::config::cluster::v3::Cluster::RANDOM);

            auto* mutable_subset_lb_config = cluster_0->mutable_lb_subset_config();

            const std::string subset_lb_config_yaml = R"EOF(
                fallback_policy: ANY_ENDPOINT
                subset_selectors:
                - keys:
                  - "version"
                  - "stage"
                  fallback_policy: NO_FALLBACK
                - keys:
                  - "version"
                  fallback_policy: ANY_ENDPOINT
                list_as_any: true
            )EOF";

            TestUtility::loadFromYaml(subset_lb_config_yaml, *mutable_subset_lb_config);
            return;
          }

          auto* policy = cluster_0->mutable_load_balancing_policy();

          const std::string policy_yaml = R"EOF(
          policies:
          - typed_extension_config:
              name: envoy.load_balancing_policies.subset
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.subset.v3.Subset
                fallback_policy: ANY_ENDPOINT
                subset_selectors:
                - keys:
                  - "version"
                  - "stage"
                  fallback_policy: NO_FALLBACK
                - keys:
                  - "version"
                  fallback_policy: ANY_ENDPOINT
                list_as_any: true
                subset_lb_policy:
                  policies:
                  - typed_extension_config:
                      name: envoy.load_balancing_policies.random
                      typed_config:
                        "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.random.v3.Random
          )EOF";

          TestUtility::loadFromYaml(policy_yaml, *policy);
        });

    if (orca) {
      config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        bootstrap.mutable_static_resources()
            ->mutable_listeners(0)
            ->mutable_connection_balance_config()
            ->mutable_exact_balance();
        auto* cluster_0 = bootstrap.mutable_static_resources()->mutable_clusters()->Mutable(0);
        auto* endpoint = cluster_0->mutable_load_assignment()->mutable_endpoints()->Mutable(0);
        // Route all three endpoints into the same subset, including the two with reports.
        for (auto& lb_endpoint : *endpoint->mutable_lb_endpoints()) {
          auto& metadata = (*lb_endpoint.mutable_metadata()->mutable_filter_metadata())["envoy.lb"];
          (*metadata.mutable_fields())["version"].set_string_value("v1");
        }
        envoy::extensions::load_balancing_policies::subset::v3::Subset subset;
        auto& typed_config = *cluster_0->mutable_load_balancing_policy()
                                  ->mutable_policies(0)
                                  ->mutable_typed_extension_config()
                                  ->mutable_typed_config();
        ASSERT_TRUE(typed_config.UnpackTo(&subset));
        TestUtility::loadFromYaml(R"EOF(
name: envoy.load_balancing_policies.client_side_weighted_round_robin
typed_config:
  "@type": type.googleapis.com/envoy.extensions.load_balancing_policies.client_side_weighted_round_robin.v3.ClientSideWeightedRoundRobin
  blackout_period: 1s
  weight_update_period: 1s
)EOF",
                                  *subset.mutable_subset_lb_policy()
                                       ->mutable_policies(0)
                                       ->mutable_typed_extension_config());
        ASSERT_TRUE(typed_config.PackFrom(subset));
      });
    }

    HttpIntegrationTest::initialize();
  }

  void runNormalLoadBalancing() {
    for (uint64_t i = 1; i <= 3; i++) {

      codec_client_ = makeHttpConnection(lookupPort("http"));

      Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                     {":path", "/"},
                                                     {":scheme", "http"},
                                                     {":authority", "example.com"},
                                                     {"version", fmt::format("v{}", i)}};

      auto response = codec_client_->makeRequestWithBody(request_headers, 0);

      waitForNextUpstreamRequest(i - 1);

      upstream_request_->encodeHeaders(default_response_headers_, true);

      ASSERT_TRUE(response->waitForEndStream());

      EXPECT_TRUE(upstream_request_->complete());
      EXPECT_TRUE(response->complete());

      cleanupUpstreamAndDownstream();
    }
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, SubsetIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(SubsetIntegrationTest, NormalLoadBalancing) {
  initializeConfig();
  runNormalLoadBalancing();
}

TEST_P(SubsetIntegrationTest, NormalLoadBalancingWithLegacyAPI) {
  initializeConfig(true);
  runNormalLoadBalancing();
}

TEST_P(SubsetIntegrationTest, WorkerPicksUseOrcaReportsFromResponses) {
  concurrency_ = 2;
  initializeConfig(/*legacy_api=*/false, /*orca=*/true);
  const Http::TestRequestHeaderMapImpl request{{":method", "GET"},
                                               {":path", "/"},
                                               {":scheme", "http"},
                                               {":authority", "example.com"},
                                               {"version", "v1"}};
  // Exact connection balancing puts these two persistent downstream connections on different
  // workers. Check the distribution on each connection to verify both workers apply the weights.
  auto first_client = makeHttpConnection(lookupPort("http"));
  auto second_client = makeHttpConnection(lookupPort("http"));
  for (const bool weights_applied : {false, true}) {
    if (weights_applied) {
      simTime().advanceTimeWait(std::chrono::seconds(2));
      test_server_->waitForWorkerThreads();
    }
    for (auto* client : {first_client.get(), second_client.get()}) {
      const uint32_t requests = weights_applied ? 18 : 3;
      std::vector<uint32_t> counts(3);
      for (uint32_t i = 0; i < requests; ++i) {
        auto response = client->makeHeaderOnlyRequest(request);
        const auto upstream = waitForNextUpstreamRequest({0, 1, 2});
        ASSERT_TRUE(upstream.has_value());
        // Close the upstream connection so the next pick is observable on a new connection.
        Http::TestResponseHeaderMapImpl response_headers{{":status", "200"},
                                                         {"connection", "close"}};
        if (*upstream != 1) {
          xds::data::orca::v3::OrcaLoadReport report;
          report.set_application_utilization(1);
          report.set_rps_fractional(*upstream == 0 ? 1 : 5);
          const auto encoded = TestUtility::getProtobufBinaryStringFromMessage(report);
          response_headers.addCopy("endpoint-load-metrics-bin",
                                   Base64::encode(encoded.data(), encoded.size()));
        }
        upstream_request_->encodeHeaders(response_headers, true);
        ASSERT_TRUE(response->waitForEndStream());
        EXPECT_EQ(response->headers().getStatusValue(), "200");
        ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
        fake_upstream_connection_.reset();
        ++counts[*upstream];
      }
      if (weights_applied) {
        // The non-reporting endpoint receives the median (3) of the reported weights (1 and 5).
        EXPECT_THAT(counts, testing::ElementsAre(2, 6, 10));
      } else {
        EXPECT_THAT(counts, testing::ElementsAre(1, 1, 1));
      }
    }
  }
  first_client->close();
  second_client->close();
}

} // namespace
} // namespace Subset
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
