#pragma once
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
namespace recovery_feedback {
// Presentation reads only this owned snapshot: never an OFX handle, host
// parameter or render mutex. Cancel ends queued work at once and running work
// at the next safe work boundary.
struct State {
 std::string title="Advanced Dirt Removal — Auto recovery";
 // Fixed before show(): the running verb, and the cancelled text when work
 // that stops early keeps nothing (empty: "Cancelled: d / n frames saved").
 std::string action="Calculating",cancelledText;
 // Work that starts at once, on the host's UI thread, never waits for a render.
 bool waitsForRender=true;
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
// Status line shared by the native panels.
inline std::string statusText(const State&s){
 const int phase=s.phase.load(),total=s.total.load(),done=std::min(std::max(s.done.load(),0),std::max(total,0));
 const bool cancelling=s.cancel.load()&&(phase==State::Queued||phase==State::Running);
 const int percent=total>0?int(100LL*done/total):0;
 char text[192];
 switch(phase){
  case State::Queued:std::snprintf(text,sizeof text,"%s",cancelling?"Cancelling...":"Waiting for Resolve to start calculation...");break;
  case State::Running:std::snprintf(text,sizeof text,"%s %d / %d frames (%d%%)",cancelling?"Cancelling":s.action.c_str(),done,total,percent);break;
  case State::Complete:std::snprintf(text,sizeof text,"Complete: %d frames",done);break;
  case State::Cancelled:if(!s.cancelledText.empty())return s.cancelledText;std::snprintf(text,sizeof text,"Cancelled: %d / %d frames saved",done,total);break;
  default:std::snprintf(text,sizeof text,"%s",s.waitsForRender?"Calculation failed. See the plug-in error.":"Stopped by an error. See the plug-in status.");
 }
 return text;
}
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
void show(const std::shared_ptr<State>&);
void shutdown();
#else
inline void show(const std::shared_ptr<State>&){}
inline void shutdown(){}
#endif
// Work that runs on the host's UI thread calls this between steps so a panel
// that shares that thread (macOS) can redraw and take a Cancel click.
#if defined(__APPLE__)
void pump();
#else
inline void pump(){}
#endif
}
