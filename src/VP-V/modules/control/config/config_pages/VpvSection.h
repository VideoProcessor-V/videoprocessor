// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The VP-V Config section (settings agent, 2026-10-24; owner decisions 2026-10-24).
//
// ONE master page for everything VP-V adds: the pathway switch (VP-V / Original), the running GPU
// budget bar (4K30 laptop reference + untimed count), "Fallbacks engaged", and one sub-page per
// unit (Input, Motion, Repair, Scaling, Colour, Dynamic Drive, Output) with directly editable
// individual settings carrying +/++/+++ GPU cost marks (Admission::CostMark), planned settings
// shown as "not yet implemented", and slots with their fallback entries.
//
// Organisation pass (2026-10-24, VpvOrganisation.h, docs/settings/organisation.md): each unit tab is
// a column of small labelled cards; VP's own Rendering-page rows and sections MOVE onto them (one
// live control per key, still bound to the Rendering page's selected profile, which the VP-V
// profile picker follows), the candidates for retirement move to the Proposed retirement tab, and
// what is left of VP's on the Rendering page sits in a collapsed "All raw settings (expert)" group.
//
// SELF-CONTAINED: this module never includes ConfigEditorWindow. The host editor reaches it only
// through Host (below) and two calls, so the hook can be re-applied to a fresh upstream
// ConfigEditorWindow (M2 rebuild). See src/VP-V/modules/control/config/README.md (section "Config pages") for the exact hook.
//
// While the VP-V pathway is on, upstream controls for the keys VP-V manages are greyed with
// "Managed by VP-V" (never removed). In Original pathway mode VP-V's controls are disabled and the
// upstream controls behave exactly as upstream.

#include <QString>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class QObject;
class QWidget;

namespace Vpv
{
	// A settings page of its own that belongs to a unit of the VP-V page (registered through the Config
	// page host as a sub-page): the unit's tab shows a button that opens it.
	struct SubPage
	{
		QString pageName;      // the page's name in the editor
		QString title;         // the button text
		QString description;   // the button's tooltip
	};

	// A card of a unit tab whose body the editor built elsewhere (e.g. VP-V's rows of the Scaling profile
	// page, VpvScalingRows.h); the VP-V page wraps it in its card frame on the unit's Main sub-page.
	struct UnitCard
	{
		QString unit;          // unit id ("scaling", "output", ...)
		QString id;            // object name part: vpv.<unit>.card.<id>
		QString title;
		QString help;
		QWidget* body = nullptr;   // ownership passes to the VP-V page
		bool advanced = false;     // true: place on the unit's Advanced sub-page instead of Main
	};
	struct Host
	{
		// The sub-pages grouped under a unit (unit id, e.g. "output"); may be empty (none).
		std::function<std::vector<SubPage>(const QString& unitId)> subPages;
		// Opens a page of the editor by its name.
		std::function<void(const QString& pageName)> openPage;
		// The stored value of key in section ("" when absent). Sections are the editor's names:
		// "vprenderer", "vprenderer.<profile>", "queue", "vpv".
		std::function<QString(const QString& section, const QString& key)> value;
		// True when key is explicitly present in section (even when empty, e.g. "camera_model =").
		// Optional: when unset, callers distinguish present-but-empty from absent via !value(...).isNull().
		std::function<bool(const QString& section, const QString& key)> hasKey;
		// Writes the value; an empty value removes the key. The host marks the document dirty.
		std::function<void(const QString& section, const QString& key, const QString& value)> setValue;
		// The profile sections under a root in file order, the default profile first, e.g.
		// profileSections("vprenderer") = { "vprenderer.Main", "vprenderer.Cinema" }; "queue" likewise.
		std::function<QStringList(const QString& root)> profileSections;
		// The object name the upstream editor gives the control of a renderer key (greying), e.g.
		// "config.vprenderer.deband_vp". May be empty: then nothing upstream is greyed.
		std::function<QString(const QString& key)> upstreamControlName;
		// The upstream widget tree the managed controls live in (greying); may be null.
		QWidget* upstreamRoot = nullptr;
		// Cards of VP-V settings that act on both pathways (VpvBothPathwayCards.h), shown below the unit
		// tabs, outside the part the Original pathway greys; may be empty (none).
		std::function<std::vector<QWidget*>()> bothPathwayCards;
		// The unit cards built elsewhere for a unit (taken: each is returned once); may be empty.
		std::function<std::vector<UnitCard>(const QString& unitId)> unitCards;
		// Live profile switch (the "Use in VP" button beside the profile picker): selects the profile in the running VP,
		// and says whether a target is available; both may be empty (no button).
		std::function<void(const QString& section)> useProfileLive;
		std::function<bool()> liveTargetAvailable;
		std::function<bool(const QString& section)> isProfileActive;
		std::function<void(QObject* context, std::function<void()> onChange)> watchActiveProfile;
	};

	// Returns VP-V's property-scoped stylesheet for dark mode (highContrast == false) or
	// structural-only high-contrast mode (highContrast == true, zero color overrides).
	QString SectionStyleSheetForMode(bool highContrast);

	// Ensures VP-V's property-scoped stylesheet rules are installed once on qApp
	// (idempotent; call before building pages to avoid post-build StyleChange cascades).
	void EnsureSectionStyleSheet();

	// Populates an already-parented VP-V page body in place (top-down, avoiding bottom-up
	// reparenting cascades). CreateSection allocates a root and delegates here.
	void PopulateSection(QWidget* root, const Host& host);

	// Rebinds an existing VP-V section's heavy tab body (vpv.units) into a brand-new vpv.section
	// shell with fresh ShellState, header controls, refresh timer, and generation guard, leaving
	// oldRoot intact for DeferredDelete teardown. When forceRefresh is true, refreshes all controls
	// and SetBy lines even if the pathway and active profile name did not change. Returns false if
	// oldRoot cannot be rebound.
	bool RebindSectionShell(QWidget* oldRoot, QWidget* newRoot, const Host& host, bool forceRefresh = false);

	// The VP-V page body (the host wraps it in its own page frame).
	QWidget* CreateSection(const Host& host);

	// Greys (vpvOn) or restores the upstream controls of the VP-V-managed keys. CreateSection
	// calls it itself; the host calls it again after it rebuilds upstream pages.
	void ApplyManagedState(const Host& host, bool vpvOn);
	// The same for the managed controls under another root (the upstream rows the VP-V page hosts).
	void ApplyManagedIn(const Host& host, QWidget* root, bool vpvOn);

	// Appends "proposed retirement" (or "proposed: hide as diagnostic") to the tooltip of every
	// upstream control of a guide section-12 candidate (coverage audit 2026-10-24). Idempotent.
	void MarkRetirements(const Host& host);

	// The pathway stored in [vpv] (default VP-V when absent).
	bool PathwayIsVpv(const Host& host);

	// Diagnostic count of currently alive Vpv::State instances (for deterministic leak verification).
	int LiveSectionStateCount();

	// Diagnostic count of hidden VP-V combo popup events deferred or purged before popup show.
	std::uint64_t DeferredHiddenPopupEventCount();

	// Decode config value bytes as UTF-8 when valid, falling back to local8Bit for legacy non-UTF-8 files.
	QString DecodeConfigValue(const std::string& raw);

	// Object names (tests and automation).
	inline QString ObjectName(const QString& part) { return QStringLiteral("vpv.") + part; }
}
