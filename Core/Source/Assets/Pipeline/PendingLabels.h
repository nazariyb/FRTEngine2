#pragma once

#include <memory>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"


/**
 * The pending-label resolver (M9c decision 30): what makes a tool-backed record whose labels wait (ERecordFlags::LabelsPending,
 * a .blend whose Analyze found no label index entry for the file's stat and settings) get its labels, without a frame poll
 * over every record. The hosts own one beside the build service that can meet such a file - the editor's and the game dev
 * hosts' project service (CAssetStage), AssetTool's build and cook - never one for the private /Engine registry.
 *
 * - **What it holds**: the LabelsPending records the registry's commits brought (its OnAssetsChanged, which it subscribes
 *   to; a change set that cannot list its changes walks every record once), each with the stat it was asked for - the file's
 *   size, write time and identity and the record's AnalyzeStamp. A record of a tool that is unavailable (GetStatus) is never
 *   held, so never asked: the host's availability watch analyzes it again when the tool comes (decision 38), and that commit
 *   brings it here.
 * - **Availability** (decision 38): each committed record of a tool importer is compared with its tool's availability now;
 *   a status of the other availability (ImporterUnavailable while the tool is there, Analyzed while it is missing - a record
 *   analyzed before a Reconfigure or a start failure that commits after it, or adopted from a snapshot) asks its
 *   re-analysis, once per stat. The availability it saw, and the reason the tool is unavailable (the cross-piece review's
 *   unavailable-2: IMP010's text), are the host's baseline: ObserveTools (when CExternalTools' generation moved) asks each
 *   met tool again, and DrainToolsChanged hands the host every tool whose availability or unavailable reason changed since,
 *   seen at a commit or there, so the host analyzes that tool's importers' records again (RequestAnalyzeImporter) and
 *   their IMP010 follows a Reconfigure from one missing location to another.
 * - **Tick** (the host's asset tick) asks CBuildService::EnsureTranslate(record, Background) for each held record not
 *   asked under its current stat: the export, Translate step alone. A load or a first BuildWorld that needs the record
 *   escalates the same step through MakePlan (decision 30's escalation), and joins it. A record asked is asked again at
 *   every Tick until the hook tells of its export, so an export that ended untold - cancelled by a module barrier or a
 *   Quiesce - is planned again (a request still open is only escalated); a file saved again while its export runs is asked
 *   again for its new stat once that export's answer, the earlier stat's, comes.
 * - **The translate-ready hook** (CBuildService::SetTranslateReadyHook, installed here; a service has one): a tool Translate
 *   step that committed Ready - asked here, by a load, by a cook - asks the registry to analyze its record's file again
 *   (CAssetRegistry::RequestAnalyze): the build service wrote the label index at that commit (decision 29), so the re-analysis
 *   finds the labels. One that committed Failed records the stat: nothing is asked again until the file or its settings
 *   change (an IMP012, a crash, a refused start are the model's message meanwhile). The hook runs inside any pump, so a
 *   blocking wait's re-analysis commits within the same wait.
 * - **An input's edit** (the cross-piece review's labels-2): a committed record that a tool importer's record reads through
 *   an upstream edge (Build | Declared, no Path: Model.Blender's "Blender.Inputs.<n>", a linked .blend or a texture whose
 *   pixels entered the export) asks the reader's re-analysis, once per stat of the input's file, so the label index's stamp
 *   check runs and a changed input makes the reader LabelsPending, which is exported as any pending record is - asked again
 *   even when its last export under the file's stat was done with (failed, or its labels not found). A removed input asks
 *   the records that read it at their last commit here, and so does a companion's edit (a file no importer claims: its file
 *   row's commit changes no record; the registry's companion ring names it); a window the registry's rings cannot list has
 *   every record of each tool importer met analyzed again.
 * - **ResolveNow** (AssetTool's build and cook, before they plan): every record of each tool importer met is analyzed again
 *   first (labels-2: a header read and its inputs' stats, never the tool), so a record adopted from a snapshot whose input
 *   changed since its export is pending too; then every held record is asked, and the build service and the registry are
 *   pumped until none is still waiting - each one's export failed, or its re-analysis committed - so a cook never sees a
 *   .blend without sub-entries for want of an export, nor one whose labels its inputs' edits made stale. An export whose
 *   re-analysis still finds no labels (a label miss that persists: N1) is warned of once, naming the file, and counted
 *   (LabelsNotFound); the build service's plans of the record then fail with the same words. A re-analysis that missed
 *   because an input the export read changed since (CBuildService::IsLabelExportStale) is no such miss: the record is asked
 *   again. A record that commits with its labels has its export forgotten (CBuildService::ForgetLabelExport). `assets
 *   scan` resolves nothing: the flag persists.
 *
 * Main thread (the registry's and the service's owner thread). The registry and the service outlive it; its destructor
 * withdraws the hook and the subscription.
 */
namespace frt::assets
{
class CAssetRegistry;
class CBuildService;
struct SAssetChangeSet;

// What a resolver did since it was made.
struct SPendingLabelsCounters
{
	uint64 Asked = 0u;        // records asked under a stat they were not asked under before (Tick's asks again not counted)
	uint64 Ready = 0u;        // translate-ready hook calls with Ready (any asker's)
	uint64 Failed = 0u;       // ... with Failed, and asks EnsureTranslate failed at once
	uint64 Reanalyzed = 0u;   // RequestAnalyze calls the Ready ones made
	uint64 Reconciled = 0u;   // RequestAnalyze calls for records committed with the other availability's status
	uint64 InputsChanged = 0u;    // RequestAnalyze calls for tool records whose input's or companion's file changed or went
	                              // (labels-2), and for every tool record after a window the registry's rings could not list
	uint64 Rechecked = 0u;        // records ResolveNow asked to analyze again before it resolved (labels-2)
	uint64 LabelsNotFound = 0u;   // exports whose re-analysis still found no labels for the stat (N1), each warned of once
};

class FRT_CORE_API CPendingLabels
{
public:
	CPendingLabels (CAssetRegistry& Registry, CBuildService& Service);
	~CPendingLabels ();
	CPendingLabels (const CPendingLabels&) = delete;
	CPendingLabels& operator= (const CPendingLabels&) = delete;

	// What a registry commit changed (the subscription calls it; a host that drains the registry itself may too).
	void OnCommit (const SAssetChangeSet& Changes);
	// The host's asset tick: EnsureTranslate for each held record not asked under its current stat.
	void Tick ();
	/**
	 * Every record of each tool importer met is analyzed again and committed first (the cross-piece review's labels-2: an
	 * input changed since its export is a miss, pending now). Then every LabelsPending record the registry holds is asked
	 * (Tick), and the build service and the registry are pumped until none is still waiting - its export failed, or its
	 * re-analysis after the export committed (with its labels, or still without, the stat it was asked for unchanged: one
	 * export per stat, the miss warned of) - or TimeoutSeconds (negative: none) ran out.
	 * An export that ended without a commit (cancelled) is asked again; when two rounds in a row move nothing and no request
	 * is open, what still waits is given up. True when nothing waits; false when something does at the timeout, or the
	 * first re-analysis did not commit within it.
	 */
	bool ResolveNow (double TimeoutSeconds = -1.0);

	// Held records that still wait for an ask, an export or their re-analysis.
	[[nodiscard]] uint32 GetWaitingCount () const;
	[[nodiscard]] SPendingLabelsCounters GetCounters () const;
	/**
	 * The external tools whose importers' records the registry's commits brought since the last call, each once per
	 * resolver (decision 40's `[assets] tools:` line: printed when such a file made the tool locate, which its record's
	 * stamp did - MakeRecordAnalyzeStamp - so the tool's status answers without locating again).
	 */
	void DrainToolsMet (TFunctionRef<void (FStringView Tool)> Visit);
	// The importers that run Tool whose records the commits brought, by name (FindImporter's), each once: what the host's
	// availability watch asks the registry to analyze again when Tool's availability changed (decision 38).
	[[nodiscard]] std::vector<FString> GetImportersOf (FStringView Tool) const;
	// Each tool the commits brought is asked its availability and unavailable reason again (GetStatus: located already, never
	// a locate): the host calls it when CExternalTools' generation moved (read before the call). A change of either from what
	// the resolver last saw is kept for DrainToolsChanged.
	void ObserveTools ();
	// The tools whose availability or unavailable reason the resolver saw change since the last call (at a commit, or in
	// ObserveTools), each once, with their availability now: the records of their importers are to be analyzed again
	// (decision 38; unavailable-2).
	void DrainToolsChanged (TFunctionRef<void (FStringView Tool, bool bAvailable)> Visit);

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}
