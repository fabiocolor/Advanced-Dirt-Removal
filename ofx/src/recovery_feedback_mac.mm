#include "recovery_feedback.h"
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <dlfcn.h>

#ifndef ADR_RECOVERY_PROGRESS_CLASS
#define ADR_RECOVERY_PROGRESS_CLASS FBCADRRecoveryProgress
#endif
#define FBCADRRecoveryProgress ADR_RECOVERY_PROGRESS_CLASS
@interface FBCADRRecoveryProgress : NSObject <NSWindowDelegate> {
@public
 std::shared_ptr<recovery_feedback::State> snapshot;
 std::chrono::steady_clock::time_point opened;
 int lastLoggedPhase,lastLoggedBucket;
}
@property(strong) NSPanel *panel;
@property(strong) NSTextField *status;
@property(strong) NSTextField *detail;
@property(strong) NSTextField *hint;
@property(strong) NSProgressIndicator *bar;
@property(strong) NSButton *button;
@property(strong) NSTimer *timer;
- (void)tick;
- (void)cancelOrClose:(id)sender;
- (BOOL)requestCancelIfBusy;
@end
static NSMutableSet<FBCADRRecoveryProgress*> *controllers;
static std::atomic<bool> presentationUsed{false};
@implementation FBCADRRecoveryProgress
- (void)tick {
 using S=recovery_feedback::State;
 const int phase=snapshot->phase.load(),done=snapshot->done.load(),total=snapshot->total.load();
 const bool busy=phase==S::Queued||phase==S::Running;
 const double elapsed=busy?std::chrono::duration<double>(std::chrono::steady_clock::now()-opened).count():snapshot->seconds.load();
 self.bar.indeterminate=phase==S::Queued||total<=0;
 if(self.bar.indeterminate)[self.bar startAnimation:nil];else{[self.bar stopAnimation:nil];self.bar.doubleValue=100.*done/std::max(1,total);}
 self.status.stringValue=[NSString stringWithUTF8String:recovery_feedback::statusText(*snapshot).c_str()];
 self.detail.stringValue=[NSString stringWithFormat:@"Elapsed: %.1f seconds%@",elapsed,busy&&snapshot->cancel?@" · stopping at a safe boundary":@""];
 const char*hint=recovery_feedback::queuedHint(*snapshot,elapsed);
 self.hint.stringValue=hint?[NSString stringWithUTF8String:hint]:@"";
 // After Cancel the button closes the panel; running work keeps stopping in the background.
 self.button.title=busy&&!snapshot->cancel?@"Cancel":@"Close";self.button.enabled=YES;
 if(self.panel.visible&&(phase!=lastLoggedPhase||done/10!=lastLoggedBucket)){
  std::fprintf(stderr,"ADR visible auto-recovery panel: %s | %s | %.0f%%\n",self.status.stringValue.UTF8String,self.detail.stringValue.UTF8String,self.bar.doubleValue);
  lastLoggedPhase=phase;lastLoggedBucket=done/10;
 }
 if(!busy){[self.timer invalidate];self.timer=nil;}
}
- (BOOL)requestCancelIfBusy {
 const int phase=snapshot->phase.load();
 if((phase==recovery_feedback::State::Queued||phase==recovery_feedback::State::Running)&&!snapshot->cancel){recovery_feedback::requestCancel(*snapshot);[self tick];return YES;}
 return NO;
}
- (void)cancelOrClose:(id)sender {
 if(![self requestCancelIfBusy])[self.panel close];
}
- (BOOL)windowShouldClose:(NSWindow*)sender {
 // The first click cancels; a second click always closes, even if the host never renders again.
 return ![self requestCancelIfBusy];
}
- (void)windowWillClose:(NSNotification*)notification {
 [self.timer invalidate];self.timer=nil;self.panel.delegate=nil;[controllers removeObject:self];
}
@end
namespace recovery_feedback {
void show(const std::shared_ptr<State>&state){
 // This is called by the host's parameter/UI callback, not by a render. Do
 // not create an NSApplication or dispatch host work from a test/background thread.
 if(!NSApp||![NSThread isMainThread])return;
 // AppKit objects and queued cleanup can outlive an OFX Unload callback. Keep
 // only this module's code resident until host exit; engine/frame resources
 // are still released normally. No loader pin is taken during plugin scan.
 if(!presentationUsed.exchange(true)){Dl_info image{};if(dladdr(reinterpret_cast<void*>(&show),&image)&&image.dli_fname)dlopen(image.dli_fname,RTLD_NOW|RTLD_LOCAL|RTLD_NODELETE);}

 if(!controllers)controllers=[NSMutableSet new];
 for(FBCADRRecoveryProgress *old in [controllers copy])if(old->snapshot->phase.load()>=State::Complete)[old.panel close];
 FBCADRRecoveryProgress *ui=[FBCADRRecoveryProgress new];ui->lastLoggedPhase=-1;ui->lastLoggedBucket=-1;ui->snapshot=state;ui->opened=std::chrono::steady_clock::now();
 ui.panel=[[NSPanel alloc] initWithContentRect:NSMakeRect(0,0,490,200) styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
 ui.panel.title=[NSString stringWithUTF8String:state->title.c_str()];ui.panel.releasedWhenClosed=NO;ui.panel.delegate=ui;
 ui.panel.hidesOnDeactivate=YES;ui.panel.floatingPanel=YES;ui.panel.becomesKeyOnlyIfNeeded=YES;
 ui.panel.collectionBehavior=NSWindowCollectionBehaviorFullScreenAuxiliary|NSWindowCollectionBehaviorMoveToActiveSpace;
 ui.status=[NSTextField labelWithString:@""];ui.status.frame=NSMakeRect(20,156,450,24);ui.status.font=[NSFont systemFontOfSize:14 weight:NSFontWeightMedium];
 ui.bar=[[NSProgressIndicator alloc]initWithFrame:NSMakeRect(20,130,450,16)];ui.bar.minValue=0;ui.bar.maxValue=100;
 ui.detail=[NSTextField labelWithString:@""];ui.detail.frame=NSMakeRect(20,99,450,22);
 ui.hint=[NSTextField wrappingLabelWithString:@""];ui.hint.frame=NSMakeRect(20,50,450,44);ui.hint.textColor=NSColor.secondaryLabelColor;ui.hint.font=[NSFont systemFontOfSize:12];
 ui.button=[NSButton buttonWithTitle:@"Cancel" target:ui action:@selector(cancelOrClose:)];ui.button.frame=NSMakeRect(370,15,100,28);ui.button.bezelStyle=NSBezelStyleRounded;
 for(NSView *v in @[ui.status,ui.bar,ui.detail,ui.hint,ui.button])[ui.panel.contentView addSubview:v];
 [controllers addObject:ui];[ui tick];
 ui.timer=[NSTimer timerWithTimeInterval:.1 repeats:YES block:^(NSTimer*){[ui tick];}];
 [[NSRunLoop mainRunLoop]addTimer:ui.timer forMode:NSRunLoopCommonModes];
 [ui.panel center];[ui.panel orderFront:nil];state->presented=ui.panel.visible;[ui tick];
}
// Work running on the main thread (inside a host UI callback) calls this between
// steps. It redraws the panels and takes clicks on them, in a private run-loop
// mode so no host timer or event handler runs inside the callback. Events for
// other windows stay queued for the host.
void pump(){
 if(!NSApp||![NSThread isMainThread]||!controllers.count)return;
 NSString *mode=@"FBCADRProgressPump";
 const NSEventMask mouse=NSEventMaskLeftMouseDown|NSEventMaskLeftMouseUp|NSEventMaskLeftMouseDragged;
 for(int n=0;n<32;++n){
  NSEvent *event=[NSApp nextEventMatchingMask:mouse untilDate:nil inMode:mode dequeue:NO];
  FBCADRRecoveryProgress *target=nil;
  for(FBCADRRecoveryProgress *ui in controllers)if(event&&event.window==ui.panel)target=ui;
  if(!target)break;
  event=[NSApp nextEventMatchingMask:mouse untilDate:nil inMode:mode dequeue:YES];
  if(event.type!=NSEventTypeLeftMouseDown)continue;
  const NSPoint at=[target.button convertPoint:event.locationInWindow fromView:nil];
  if(NSPointInRect(at,target.button.bounds))[target cancelOrClose:target.button];
 }
 for(FBCADRRecoveryProgress *ui in [controllers copy]){[ui tick];[ui.panel displayIfNeeded];}
 [CATransaction flush];
}
void shutdown(){
 if(!presentationUsed.load())return;
 auto close=^{for(FBCADRRecoveryProgress *ui in [controllers copy]){ui->snapshot->cancel=true;ui->snapshot->phase=State::Cancelled;[ui.panel close];}[controllers removeAllObjects];};
 if([NSThread isMainThread])close();else dispatch_async(dispatch_get_main_queue(),close);
}
}
