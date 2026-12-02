#pragma once
#include <atomic>
#include <memory>
#include <string>
namespace recovery_feedback {
// Presentation reads only this owned snapshot: never an OFX handle, host
// parameter or render mutex. Cancel ends queued work at once and running work
// at the next safe work boundary.
struct State {
 std::string title="Advanced Dirt Removal — Auto recovery";
 enum Phase {Queued,Running,Complete,Cancelled,Failed};
 std::atomic<int> phase{Queued},done{0},total{0};
 std::atomic<double> seconds{0};
 std::atomic<bool> cancel{false},presented{false};
 // Thumbnail renders the host made while this request waited for a full render.
 std::atomic<int> thumbnailsWhileQueued{0};
};
// A panel's Cancel or close button. Work that has not started ends at once, so
// the panel never waits for a render the host may not make (for example with
// Bypass on). Running work stops at its next safe boundary.
inline void requestCancel(State&s){
 s.cancel=true;
 int queued=State::Queued;s.phase.compare_exchange_strong(queued,State::Cancelled);
}
// Shown while the request still waits after a few seconds. Returns nullptr when
// no hint applies. Resolve draws thumbnails but not the node when Bypass is on.
inline const char*queuedHint(const State&s,double secondsWaiting){
 if(s.phase.load()!=State::Queued||s.cancel.load()||secondsWaiting<3)return nullptr;
 return s.thumbnailsWhileQueued.load()>0
  ?"Resolve is drawing thumbnails but not this node. Turn off Bypass (Shift+D) and keep the playhead on this clip."
  :"Resolve hasn't rendered this node yet. Keep the playhead on this clip and check that Bypass (Shift+D) is off.";
}
#if defined(__APPLE__) || defined(_WIN32)
void show(const std::shared_ptr<State>&);
void shutdown();
#else
inline void show(const std::shared_ptr<State>&){}
inline void shutdown(){}
#endif
}
