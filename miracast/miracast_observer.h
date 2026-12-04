/*
 * miracast_observer.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_MIRACAST_OBSERVER_H_
#define AV_CAST_MIRACAST_MIRACAST_OBSERVER_H_

#include <string>
#include <vector>

#include "av_cast/miracast/miracast_config.h"
#include "av_cast/miracast/wfd/wfd_parameters.h"
#include "base/errors.h"
#include "base/net/wifi_p2p/wifi_p2p_types.h"

namespace ave {
namespace cast {
namespace miracast {

class MiracastObserver {
 public:
  virtual ~MiracastObserver() = default;

  virtual void OnStateChanged(MiracastSinkState state) = 0;

  virtual void OnPeersChanged(const std::vector<MiracastPeer>& /*peers*/) {}

  virtual void OnConnectionRequested(
      const base::WifiP2pConnectionRequest& /*request*/) {}

  virtual void OnParametersNegotiated(const WfdSessionParameters& /*params*/) {}

  virtual void OnError(status_t error, const std::string& detail) = 0;
};

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_MIRACAST_OBSERVER_H_
