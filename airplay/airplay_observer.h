/*
 * airplay_observer.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AIRPLAY_OBSERVER_H_
#define AV_CAST_AIRPLAY_AIRPLAY_OBSERVER_H_

#include <string>

#include "av_cast/airplay/airplay_config.h"
#include "base/errors.h"

namespace ave {
namespace cast {
namespace airplay {

// Observer interface for AirPlaySink lifecycle, client, and error events.
// All callbacks are delivered on AirPlaySink's control TaskRunner (never on
// the shared network io_thread).
class AirPlayObserver {
 public:
  virtual ~AirPlayObserver() = default;

  virtual void OnStateChanged(AirPlaySinkState state) = 0;
  virtual void OnClientConnected(const AirPlayClientInfo& /*client*/) {}
  virtual void OnClientDisconnected(const AirPlayClientInfo& /*client*/) {}
  virtual void OnVideoFormatChanged(int /*width*/,
                                    int /*height*/,
                                    const std::string& /*mime*/) {}
  virtual void OnAudioVolumeChanged(float /*volume_db*/) {}
  virtual void OnError(status_t error, const std::string& detail) = 0;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AIRPLAY_OBSERVER_H_
