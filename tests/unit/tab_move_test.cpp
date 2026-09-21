// Moving a BView between two windows (docs/TABS_PLAN.md §7.2).
//
// Cross-window tab moves rest on one assumption: a BView can be removed
// from one window's hierarchy and added to another's, keeping its state,
// and its AttachedToWindow hook runs again in the new window so it can
// re-point anything that cached the old one. Neither Genio nor
// WebPositive2 ships cross-window tab drag, so there is no precedent in
// the tree to copy — §7.2 says outright "we would be first" and to budget
// debugging time. This pins the premise down before the feature is built
// on top of it.
//
// Requires a running app_server, like any BWindow test.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <Application.h>
#include <Messenger.h>
#include <Rect.h>
#include <StringView.h>
#include <View.h>
#include <Window.h>

namespace {

struct AppFixture {
	BApplication app { "application/x-vnd.claude-tabmove-test" };
};

// A view that records how often it has been attached, and to which
// window — standing in for ChatTabView, whose AttachedToWindow re-points
// its session's BMessenger at its new home.
class TravellingView : public BView {
public:
	TravellingView()
		:
		BView(BRect(0, 0, 50, 50), "traveller", B_FOLLOW_NONE, B_WILL_DRAW)
	{
	}

	void AttachedToWindow() override
	{
		BView::AttachedToWindow();
		fAttachCount.fetch_add(1);
		// What the real view does with this hook: capture a messenger to
		// whichever window it now lives in.
		fHome = BMessenger(this);
	}

	int32 AttachCount() const { return fAttachCount.load(); }
	BMessenger Home() const   { return fHome; }

	// Arbitrary state that must survive the move, standing in for the
	// transcript and the session.
	std::string payload;

private:
	std::atomic<int32> fAttachCount { 0 };
	BMessenger         fHome;
};

// A plain window that can be locked and torn down predictably.
class Host : public BWindow {
public:
	explicit Host(const char* name)
		:
		BWindow(BRect(100, 100, 400, 400), name, B_TITLED_WINDOW,
		        B_AVOID_FOCUS | B_NOT_ZOOMABLE)
	{
	}
};

void Settle()
{
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

} // namespace


TEST_CASE("a view moves between windows keeping its state")
{
	AppFixture fixture;

	Host* source = new Host("source");
	Host* target = new Host("target");
	source->Show();
	target->Show();
	Settle();

	TravellingView* view = new TravellingView();
	view->payload = "a conversation's worth of state";

	source->Lock();
	source->AddChild(view);
	source->Unlock();
	Settle();

	REQUIRE(view->AttachCount() == 1);

	// Detach on the source's thread, add on the target's — never both
	// locked at once, which is what §7.2 rules out.
	source->Lock();
	view->RemoveSelf();
	source->Unlock();

	target->Lock();
	target->AddChild(view);
	target->Unlock();
	Settle();

	// Attached a second time, so the hook that re-points a cached
	// messenger does run on the move.
	CHECK(view->AttachCount() == 2);
	// State came across untouched.
	CHECK(view->payload == "a conversation's worth of state");
	// And it now belongs to the target.
	CHECK(view->Window() == target);

	target->Lock(); target->Quit();
	source->Lock(); source->Quit();
}


TEST_CASE("the re-attached view's messenger targets the new window")
{
	// The specific failure this guards: a BMessenger caches its looper.
	// One captured before the move keeps pointing at the old window, so a
	// moved conversation would stream into the window it just left.
	AppFixture fixture;

	Host* source = new Host("source2");
	Host* target = new Host("target2");
	source->Show();
	target->Show();
	Settle();

	TravellingView* view = new TravellingView();
	source->Lock();
	source->AddChild(view);
	source->Unlock();
	Settle();

	const BMessenger before = view->Home();
	CHECK(before.IsValid());

	source->Lock();
	view->RemoveSelf();
	source->Unlock();

	target->Lock();
	target->AddChild(view);
	target->Unlock();
	Settle();

	const BMessenger after = view->Home();
	REQUIRE(after.IsValid());

	// The messenger taken after the move resolves to the target window.
	// Target() hands back the HANDLER (the view); the looper — the window
	// the message would actually be delivered to — comes out of the
	// out-parameter, and that is the part that must have changed.
	BLooper* afterLooper = nullptr;
	BHandler* afterHandler = after.Target(&afterLooper);
	CHECK(afterHandler == static_cast<BHandler*>(view));
	CHECK(afterLooper == static_cast<BLooper*>(target));

	BLooper* beforeLooper = nullptr;
	before.Target(&beforeLooper);
	CHECK(beforeLooper == static_cast<BLooper*>(source));
	CHECK(afterLooper != beforeLooper);

	target->Lock(); target->Quit();
	source->Lock(); source->Quit();
}


TEST_CASE("a detached view survives with no parent at all")
{
	// The handoff is asynchronous: the view is parentless between the
	// source detaching it and the target adding it. If that window were
	// fatal, the whole design in §7.2 would have to change.
	AppFixture fixture;

	Host* source = new Host("source3");
	source->Show();
	Settle();

	TravellingView* view = new TravellingView();
	view->payload = "in transit";

	source->Lock();
	source->AddChild(view);
	source->Unlock();
	Settle();

	source->Lock();
	view->RemoveSelf();
	source->Unlock();

	// Deliberately sit in the gap, as a posted message would.
	Settle();

	CHECK(view->Window() == nullptr);
	CHECK(view->payload == "in transit");

	delete view;   // nobody adopted it; the mover still owns it
	source->Lock(); source->Quit();
}
