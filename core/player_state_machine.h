// Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
#ifndef AVP_CORE_PLAYER_STATE_MACHINE_H_
#define AVP_CORE_PLAYER_STATE_MACHINE_H_

#include <functional>
#include "../api/player_interface.h"
#include "boost/sml.hpp"

namespace ave::player {
namespace lifecycle {
enum class Event {
  kSetSource,
  kPrepare,
  kPrepared,
  kFailure,
  kStart,
  kPause,
  kSeek,
  kComplete,
  kStop,
  kStopped,
  kReset,
  kResetDone,
};
enum class Action {
  kSetSource,
  kPrepare,
  kPrepared,
  kFailure,
  kStart,
  kResume,
  kRestart,
  kRememberStart,
  kCancelStart,
  kPause,
  kSeek,
  kComplete,
  kStop,
  kReset,
  kResetDone,
};
struct Context {
  std::function<void(Action)> act;
  std::function<bool()> has_source;
};
template <PlayerState S>
struct State {};
template <Event E>
struct Input {};
template <Action A>
// Boost.SML's action adapter instantiates a C-style cast at this boundary.
// NOLINTNEXTLINE(google-readability-casting,modernize-avoid-c-style-cast)
inline constexpr auto Run = [](Context& c) { c.act(A); };
struct Definition {
  auto operator()() const {
    using boost::sml::event;
    using boost::sml::make_transition_table;
    using boost::sml::state;
    constexpr auto idle = state<State<PlayerState::kIdle>>;
    constexpr auto preparing = state<State<PlayerState::kPreparing>>;
    constexpr auto prepared = state<State<PlayerState::kPrepared>>;
    constexpr auto playing = state<State<PlayerState::kPlaying>>;
    constexpr auto paused = state<State<PlayerState::kPaused>>;
    constexpr auto completed = state<State<PlayerState::kPlaybackCompleted>>;
    constexpr auto stopping = state<State<PlayerState::kStopping>>;
    constexpr auto stopped = state<State<PlayerState::kStopped>>;
    constexpr auto resetting = state<State<PlayerState::kResetting>>;
    constexpr auto error = state<State<PlayerState::kError>>;
    const auto source = [](Context& c) { return c.has_source(); };
    return make_transition_table(
        *idle + event<Input<Event::kSetSource>> / Run<Action::kSetSource>,
        idle + event<Input<Event::kPrepare>>[source] / Run<Action::kPrepare> =
            preparing,
        stopped + event<Input<Event::kPrepare>>[source] /
                      Run<Action::kPrepare> = preparing,
        preparing + event<Input<Event::kPrepared>> / Run<Action::kPrepared> =
            prepared,
        preparing + event<Input<Event::kStart>> / Run<Action::kRememberStart>,
        preparing + event<Input<Event::kPause>> / Run<Action::kCancelStart>,
        prepared + event<Input<Event::kPause>> / Run<Action::kCancelStart>,
        prepared + event<Input<Event::kStart>> / Run<Action::kStart> = playing,
        paused + event<Input<Event::kStart>> / Run<Action::kResume> = playing,
        completed + event<Input<Event::kStart>> / Run<Action::kRestart> =
            playing,
        playing + event<Input<Event::kStart>> / [] {},
        paused + event<Input<Event::kPause>> / [] {},
        playing + event<Input<Event::kPause>> / Run<Action::kPause> = paused,
        playing + event<Input<Event::kComplete>> / Run<Action::kComplete> =
            completed,
        paused + event<Input<Event::kComplete>> / Run<Action::kComplete> =
            completed,
        prepared + event<Input<Event::kSeek>> / Run<Action::kSeek>,
        playing + event<Input<Event::kSeek>> / Run<Action::kSeek>,
        paused + event<Input<Event::kSeek>> / Run<Action::kSeek>,
        completed + event<Input<Event::kSeek>> / Run<Action::kSeek> = paused,
        preparing + event<Input<Event::kFailure>> / Run<Action::kFailure> =
            error,
        prepared + event<Input<Event::kFailure>> / Run<Action::kFailure> =
            error,
        playing + event<Input<Event::kFailure>> / Run<Action::kFailure> = error,
        paused + event<Input<Event::kFailure>> / Run<Action::kFailure> = error,
        completed + event<Input<Event::kFailure>> / Run<Action::kFailure> =
            error,
        idle + event<Input<Event::kStop>> / Run<Action::kStop> = stopping,
        preparing + event<Input<Event::kStop>> / Run<Action::kStop> = stopping,
        prepared + event<Input<Event::kStop>> / Run<Action::kStop> = stopping,
        playing + event<Input<Event::kStop>> / Run<Action::kStop> = stopping,
        paused + event<Input<Event::kStop>> / Run<Action::kStop> = stopping,
        completed + event<Input<Event::kStop>> / Run<Action::kStop> = stopping,
        error + event<Input<Event::kStop>> / Run<Action::kStop> = stopping,
        stopping + event<Input<Event::kStop>> / [] {},
        resetting + event<Input<Event::kStop>> / [] {},
        stopped + event<Input<Event::kStop>> / [] {},
        stopping + event<Input<Event::kStopped>> = stopped,
        idle + event<Input<Event::kReset>> / Run<Action::kReset> = resetting,
        preparing + event<Input<Event::kReset>> / Run<Action::kReset> =
            resetting,
        prepared + event<Input<Event::kReset>> / Run<Action::kReset> =
            resetting,
        playing + event<Input<Event::kReset>> / Run<Action::kReset> = resetting,
        paused + event<Input<Event::kReset>> / Run<Action::kReset> = resetting,
        completed + event<Input<Event::kReset>> / Run<Action::kReset> =
            resetting,
        error + event<Input<Event::kReset>> / Run<Action::kReset> = resetting,
        stopped + event<Input<Event::kReset>> / Run<Action::kReset> = resetting,
        stopping + event<Input<Event::kReset>> = resetting,
        resetting + event<Input<Event::kReset>> / [] {},
        resetting + event<Input<Event::kResetDone>> / Run<Action::kResetDone> =
            idle);
  }
};
}  // namespace lifecycle

// Accessed exclusively by the Player Looper. No independent writable state.
class PlayerStateMachine {
 public:
  explicit PlayerStateMachine(lifecycle::Context context)
      : context_(std::move(context)), machine_(context_) {}
  bool Process(lifecycle::Event event) {
    using lifecycle::Event;
#define AVP_EVENT(name) \
  case Event::name:     \
    return machine_.process_event(lifecycle::Input<Event::name>{})
    switch (event) {
      AVP_EVENT(kSetSource);
      AVP_EVENT(kPrepare);
      AVP_EVENT(kPrepared);
      AVP_EVENT(kFailure);
      AVP_EVENT(kStart);
      AVP_EVENT(kPause);
      AVP_EVENT(kSeek);
      AVP_EVENT(kComplete);
      AVP_EVENT(kStop);
      AVP_EVENT(kStopped);
      AVP_EVENT(kReset);
      AVP_EVENT(kResetDone);
    }
#undef AVP_EVENT
    return false;
  }
  PlayerState Current() const {
    PlayerState result = PlayerState::kIdle;
    machine_.visit_current_states([&](auto state) {
      if constexpr (requires { Value(typename decltype(state)::type{}); }) {
        result = Value(typename decltype(state)::type{});
      }
    });
    return result;
  }

 private:
  template <PlayerState S>
  static PlayerState Value(lifecycle::State<S>) {
    return S;
  }
  lifecycle::Context context_;
  boost::sml::sm<lifecycle::Definition> machine_;
};
}  // namespace ave::player
#endif
