// chat_window_find.cpp — ChatWindow's "find in conversation" (Cmd-F)
// methods, split out of chat_window.cpp for navigability. These implement
// ChatWindow:: members declared in chat_window.h; they share the class's
// private state like any other ChatWindow method.

#include "chat_window.h"

#include <cctype>
#include <string>
#include <vector>

#include <SplitView.h>
#include <TextControl.h>
#include <TextView.h>

// ---------------------------------------------------------------------------
// Find in conversation (Cmd-F)
// ---------------------------------------------------------------------------

void ChatWindow::_ToggleFindBar()
{
	if (!fTab->fFindBar) return;
	if (fTab->fFindBar->IsHidden()) {
		// The find bar lives inside the input pane; if that pane is collapsed
		// (View > Input), revealing the find bar alone would draw nothing.
		// Show the pane first so the find bar is actually visible.
		if (fTab->fInputPane && fTab->fInputPane->IsHidden()) {
			fTab->fInputPane->Show();
			if (fInputItem) fInputItem->SetMarked(true);
			if (fTab->fVSplit) {
				fTab->fVSplit->InvalidateLayout(true);
				fTab->fVSplit->Relayout();
			}
		}
		fTab->fFindBar->Show();
		if (fTab->fFindField) {
			// Pre-fill with the current selection, if any, then focus.
			int32 selStart = 0, selEnd = 0;
			fTab->fOutput->GetSelection(&selStart, &selEnd);
			if (selEnd > selStart && (selEnd - selStart) < 128) {
				std::string sel(fTab->fOutput->Text() + selStart, selEnd - selStart);
				fTab->fFindField->SetText(sel.c_str());
			}
			fTab->fFindField->MakeFocus(true);
			if (BTextView* tv = fTab->fFindField->TextView())
				tv->SelectAll();
		}
		fTab->fFindMatchStart = -1;
	} else {
		fTab->fFindBar->Hide();
		fTab->fInput->MakeFocus(true);
	}
}

// Select and scroll to the next (forward) or previous match of the find
// field's text, searching case-insensitively over the chat output. Wraps
// around the ends. Updates the "n / total" counter.
void ChatWindow::_FindNext(bool forward)
{
	if (!fTab->fFindField || !fTab->fOutput) return;
	const char* raw = fTab->fFindField->Text();
	const std::string needle = raw ? raw : "";
	if (needle.empty()) {
		if (fTab->fFindStatus) fTab->fFindStatus->SetText("");
		return;
	}

	// Case-insensitive haystack/needle copies.
	auto lower = [](std::string s) {
		for (char& c : s) c = static_cast<char>(std::tolower((unsigned char)c));
		return s;
	};
	const std::string hay = lower(fTab->fOutput->Text());
	const std::string ndl = lower(needle);

	// Count all matches and find the current/next one in the chosen
	// direction relative to fTab->fFindMatchStart.
	std::vector<size_t> matches;
	for (size_t p = hay.find(ndl); p != std::string::npos;
	     p = hay.find(ndl, p + 1))
		matches.push_back(p);

	if (matches.empty()) {
		if (fTab->fFindStatus) fTab->fFindStatus->SetText("not found");
		fTab->fFindMatchStart = -1;
		return;
	}

	// Pick the target index relative to the current match (wraps).
	int target = 0;
	if (fTab->fFindMatchStart < 0) {
		target = forward ? 0 : static_cast<int>(matches.size()) - 1;
	} else {
		// Locate the current match's index.
		int cur = 0;
		for (size_t i = 0; i < matches.size(); ++i)
			if (static_cast<int32>(matches[i]) == fTab->fFindMatchStart) { cur = static_cast<int>(i); break; }
		const int n = static_cast<int>(matches.size());
		target = forward ? (cur + 1) % n : (cur - 1 + n) % n;
	}

	const size_t start = matches[target];
	const int32  s = static_cast<int32>(start);
	const int32  e = static_cast<int32>(start + ndl.size());
	fTab->fFindMatchStart = s;

	fTab->fOutput->Select(s, e);
	fTab->fOutput->ScrollToSelection();

	if (fTab->fFindStatus) {
		const std::string label = std::to_string(target + 1) + " / "
		                        + std::to_string(matches.size());
		fTab->fFindStatus->SetText(label.c_str());
	}
}
