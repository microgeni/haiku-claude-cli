/*
 * Copyright 2024, Andrea Anzani
 * All rights reserved. Distributed under the terms of the MIT license.
 */
#pragma once


#include <CardView.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <StringView.h>


class GTabScrollLeftButton;
class TabsContainer;
class GTabScrollRightButton;
class GTabMenuTabButton;
class GTabButton;
class GTab;

typedef uint32 tab_affinity;

// TODO:
// Implement B_WIDTH_FROM_WIDEST
class GTabView : public BGroupView {
	public:
					GTabView(const char* name,
							 tab_affinity affinity,
							 orientation content_orientation = B_HORIZONTAL,
							 button_width width = B_WIDTH_AS_USUAL,
							 bool closeButton = false,
							 bool menuButton = false);

			GTab*	AddTab(const char* label, BView* view, int32 index = -1);

	button_width	TabWidth() const;

			void	UpdateScrollButtons(bool left, bool right);

			void	AttachedToWindow() override;
			void	MessageReceived(BMessage* message) override;

			void	MoveTabs(GTab* fromTab, GTab* toTab, TabsContainer* fromContainer);
			void	SelectTab(GTab* tab);

			void	EnsureSelectedIsDisplayed();

			// [claude-cli local patch] Show or hide the whole tab strip
			// (scroll buttons + tabs + menu button) while leaving the card
			// view untouched. The strip is a single layout item, so hiding
			// it lets the BGroupLayout collapse and reflow on its own —
			// no geometry maths, unlike BTabView-based tab views.
			//
			// Used to auto-hide the bar when only one tab is open, matching
			// Haiku's Terminal (SmartTabView) and WebPositive's
			// "Show tabs if only one page is open" preference.
			void	SetTabBarVisible(bool visible);
			bool	IsTabBarVisible() const;

	virtual void	OnMenuTabButton();

	protected:

			void	AddTab(GTab* tab, BView* view, int32 index = -1);

	// [claude-cli local patch] Parameter names elided in these empty
	// default hooks: they are inline in the header, so every TU that
	// includes it (chat_window.cpp, chat_tab_view.cpp, …) would otherwise
	// emit -Wunused-parameter under our -Wextra build. Purely cosmetic;
	// subclasses that override them still name their parameters.
	virtual void	OnTabRemoved(GTab* /*tab*/) {};
	virtual void	OnTabAdded(GTab* /*tab*/, BView* /*view*/) {};
	virtual void	OnTabSelected(GTab* /*tab*/) {};

	TabsContainer*	Container() const { return fTabsContainer; }
			void	DestroyTabAndView(GTab* tab); //Remove and delete a tab and the view.

		virtual GTab*	CreateTabView(const char* label);
		virtual GTab*	CreateTabView(GTab* clone);

			BCardView*	CardView() const { return fCardView;}
		virtual BMenuItem* CreateMenuItem(GTab*);


	private:
		void	_Init(tab_affinity affinity);
		void	_FixContentOrientation(BView* view);
		void	_AddViewToCard(BView* view, int32 index);

		GTabScrollLeftButton*	fScrollLeftTabButton;
		TabsContainer*			fTabsContainer;
		GTabScrollRightButton*	fScrollRightTabButton;
		GTabMenuTabButton*		fTabMenuTabButton;
		BCardView*				fCardView;
		// [claude-cli local patch] Layout item wrapping the horizontal tab
		// strip, retained so SetTabBarVisible() can collapse it.
		BLayoutItem*			fTabStripItem;
		button_width			fWidth;
		orientation				fContentOrientation;
		bool					fCloseButton;
		bool					fMenuButton;
};
