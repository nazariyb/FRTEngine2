#include "Assets/Browsing/EditorAssetState.h"

#include <algorithm>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>
#include <utility>

#include "Assets/Registry/RegistryTypes.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
constexpr int64 kFormatVersion = 1;
// Far more than anyone has, and few enough that a broken file costs nothing.
constexpr size_t kMaxFolders = 4096u;
constexpr size_t kMaxRecentTypes = 256u;
constexpr size_t kMaxPanels = 256u;
constexpr float kMinStoredTileSize = 1.0f;
constexpr float kMaxStoredTileSize = 64.0f;

void AddKey (reflect::CDataTreeBuilder& Builder, FStringView Key)
{
	Builder.Key(Key, 0u, 0u);
}

void AddText (reflect::CDataTreeBuilder& Builder, FStringView Key, FStringView Text)
{
	AddKey(Builder, Key);
	Builder.Scalar(Text, reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
}

void AddPlain (reflect::CDataTreeBuilder& Builder, FStringView Key, FStringView Text)
{
	AddKey(Builder, Key);
	Builder.Scalar(Text, reflect::EScalarStyle::Plain, 0u, 0u);
}

void AddBool (reflect::CDataTreeBuilder& Builder, FStringView Key, bool bValue)
{
	AddPlain(Builder, Key, bValue ? FStringView("true") : FStringView("false"));
}

void AddTexts (reflect::CDataTreeBuilder& Builder, FStringView Key, std::span<const FString> Texts)
{
	AddKey(Builder, Key);
	Builder.BeginSequence(0u, 0u);
	for (const FString& text : Texts)
	{
		Builder.Scalar(text, reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
	}
	Builder.End();
}

[[nodiscard]] FStringView GetPanelName (const RememberedPanel_D& Panel) noexcept
{
	return Panel.Name.View();
}

// "<guid>", or "<guid>:<sub id>".
[[nodiscard]] FString FormatId (const SAssetId& Id)
{
	return Id.IsMainAsset() ? Id.Guid.ToString() : FString::Format("{}:{}", Id.Guid.ToString(), Id.SubId);
}

[[nodiscard]] SAssetId ParseId (FStringView Text)
{
	const SStringSplit split = Text.SplitFirst(':');
	const std::optional<SGuid> guid = SGuid::Parse(split.Left);
	const std::optional<uint64> subId = split.bFound ? split.Right.TryParse<uint64>() : std::optional<uint64>(0u);
	return guid.has_value() && subId.has_value() ? SAssetId { *guid, *subId } : SAssetId {};
}


// Reads the file's values, counting those that say nothing.
class StateReader_T
{
public:
	// The child of Map, when it is there and it is not null.
	[[nodiscard]] static reflect::HDataNode Find (reflect::HDataNode Map, FStringView Key)
	{
		const reflect::HDataNode node = Map.IsMap() ? Map.FindChild(Key) : reflect::HDataNode();
		return node.IsValid() && !node.IsNull() ? node : reflect::HDataNode();
	}

	// What Map has beside Known is not this editor's.
	void CheckKeys (reflect::HDataNode Map, FStringView What, std::span<const FStringLiteral> Known)
	{
		if (Map.IsValid() && !Map.IsMap())
		{
			Ignore(FString::Format("{} is not a map", What));
		}
		for (uint32 i = 0u; Map.IsMap() && i < Map.GetCount(); ++i)
		{
			const FStringView key = Map.GetKey(i);
			if (std::ranges::none_of(Known, [key] (const FStringLiteral& Name) { return key == FStringView(Name); }))
			{
				Ignore(FString::Format("'{}' of {} is not known here", key, What));
			}
		}
	}

	void Ignore (FString Why)
	{
		if (Count++ == 0u)
		{
			First = std::move(Why);
		}
	}

	void ReadFlag (reflect::HDataNode Map, FStringView Key, bool& bOut)
	{
		if (const reflect::HDataNode node = Find(Map, Key); node.IsValid())
		{
			if (const std::optional<bool> value = node.AsBool())
			{
				bOut = *value;
				return;
			}
			Ignore(FString::Format("{} is not true or false", Key));
		}
	}

	// A text that Accept takes.
	template <typename TAccept>
	void ReadText (reflect::HDataNode Map, FStringView Key, TAccept&& Accept)
	{
		if (const reflect::HDataNode node = Find(Map, Key); node.IsValid())
		{
			const std::optional<FStringView> text = node.AsText();
			if (!text.has_value() || !Accept(*text))
			{
				Ignore(FString::Format("{} makes no sense", Key));
			}
		}
	}

	template <typename TAccept>
	void ReadTexts (reflect::HDataNode Node, FStringView What, TAccept&& Accept)
	{
		if (Node.IsValid() && !Node.IsSequence())
		{
			Ignore(FString::Format("{} is not a list", What));
		}
		for (uint32 i = 0u; Node.IsSequence() && i < Node.GetCount(); ++i)
		{
			const std::optional<FStringView> text = Node.GetValue(i).AsText();
			if (!text.has_value() || !Accept(*text))
			{
				Ignore(FString::Format("{} has an entry that makes no sense", What));
			}
		}
	}

	[[nodiscard]] FString GetProblem () const
	{
		return Count < 2u ? First : FString::Format("{}, and {} more", First, Count - 1u);
	}

private:
	FString First;
	uint32 Count = 0u;
};
}


void NoteRecentAsset (EditorAssetState_D& State, FStringView Type, const SAssetId& Asset)
{
	if (!Asset.IsValid())
	{
		return;
	}
	auto recent = std::ranges::lower_bound(
		State.Recent, Type, {}, [] (const RecentAssets_D& Known) { return Known.Type.View(); });
	if (recent == State.Recent.end() || recent->Type.View() != Type)
	{
		recent = State.Recent.insert(recent, RecentAssets_D { FString(Type), {} });
	}
	std::vector<SAssetId>& assets = recent->Assets;
	std::erase(assets, Asset);
	assets.insert(assets.begin(), Asset);
	if (assets.size() > kMaxRecentAssets)
	{
		assets.resize(kMaxRecentAssets);
	}
}

const std::vector<SAssetId>* FindRecentAssets (const EditorAssetState_D& State, FStringView Type)
{
	for (const RecentAssets_D& recent : State.Recent)
	{
		if (recent.Type.View() == Type)
		{
			return &recent.Assets;
		}
	}
	return nullptr;
}

void NotePanel (EditorAssetState_D& State, FStringView Name, bool bOpen)
{
	const auto known = std::ranges::lower_bound(State.Panels, Name, {}, &GetPanelName);
	if (known != State.Panels.end() && known->Name.View() == Name)
	{
		known->bOpen = bOpen;
		return;
	}
	State.Panels.insert(known, RememberedPanel_D { FString(Name), bOpen });
}

bool IsPanelOpen (const EditorAssetState_D& State, FStringView Name, bool bDefault)
{
	const auto known = std::ranges::lower_bound(State.Panels, Name, {}, &GetPanelName);
	return known != State.Panels.end() && known->Name.View() == Name ? known->bOpen : bDefault;
}

FString EmitEditorAssetState (const EditorAssetState_D& State)
{
	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u);
	AddPlain(builder, "FormatVersion", FString::Format("{}", kFormatVersion));
	AddKey(builder, "Browser");
	builder.BeginMap(0u, 0u);
	AddText(builder, "Folder", State.Folder);
	AddPlain(builder, "TileSize", FString::Format("{}", State.TileSize));
	AddText(builder, "Sort", State.SortColumn);
	AddBool(builder, "Descending", State.bSortDescending);
	AddTexts(builder, "Expanded", State.ExpandedFolders);
	builder.End();
	AddKey(builder, "Recent");
	builder.BeginMap(0u, 0u);
	for (const RecentAssets_D& recent : State.Recent)
	{
		std::vector<FString> ids;
		for (const SAssetId& id : recent.Assets)
		{
			ids.push_back(FormatId(id));
		}
		AddTexts(builder, recent.Type, ids);
	}
	builder.End();
	AddKey(builder, "Csv");
	builder.BeginMap(0u, 0u);
	AddText(builder, "Delimiter", FStringView(&State.CsvDelimiter, 1u));
	AddText(builder, "DecimalSign", FStringView(&State.CsvDecimalSign, 1u));
	AddBool(builder, "ForExcel", State.bCsvForExcel);
	builder.End();
	AddKey(builder, "Panels");
	builder.BeginMap(0u, 0u);
	for (const RememberedPanel_D& panel : State.Panels)
	{
		AddBool(builder, panel.Name, panel.bOpen);
	}
	builder.End();
	builder.End();

	static constexpr FStringLiteral kRootKeys[] = { "FormatVersion", "Browser", "Recent", "Csv", "Panels" };
	static constexpr FStringLiteral kBrowserKeys[] = { "Folder", "TileSize", "Sort", "Descending", "Expanded" };
	static constexpr FStringLiteral kCsvKeys[] = { "Delimiter", "DecimalSign", "ForExcel" };
	const reflect::SEmitRule rules[] = {
		{ "", kRootKeys },
		{ "Browser", kBrowserKeys },
		{ "Recent", {}, false, true },
		{ "Csv", kCsvKeys },
		{ "Panels", {}, false, true },
	};
	reflect::CDataTree tree;
	FString text;
	if (!builder.Finish(tree) || !reflect::EmitCanonical(tree, reflect::SEmitPolicy { rules }, text))
	{
		return {};
	}
	return text;
}

EditorAssetStateText_D ParseEditorAssetState (FStringView Text)
{
	EditorAssetStateText_D result;
	EditorAssetState_D& state = result.State;
	reflect::CDataTree tree;
	SDiagnostic error;
	if (!reflect::ParseYaml(Text, tree, &error))
	{
		result.Problem = FString::Format("line {}: {}", error.Line, error.Message);
		return result;
	}
	const reflect::HDataNode root = tree.GetRoot();
	const std::optional<int64> version =
		root.IsMap() ? root.FindChild("FormatVersion").AsInt64() : std::optional<int64>();
	if (version != kFormatVersion)
	{
		result.bNewer = version.has_value() && *version > kFormatVersion;
		result.Problem = version.has_value()
			? FString::Format("it has the format {}, and this editor reads {}", *version, kFormatVersion)
			: FString("it says no FormatVersion");
		return result;
	}
	StateReader_T reader;
	static constexpr FStringLiteral kRootKeys[] = { "FormatVersion", "Browser", "Recent", "Csv", "Panels" };
	reader.CheckKeys(root, "the file", kRootKeys);

	static constexpr FStringLiteral kBrowserKeys[] = { "Folder", "TileSize", "Sort", "Descending", "Expanded" };
	const reflect::HDataNode browser = reader.Find(root, "Browser");
	reader.CheckKeys(browser, "Browser", kBrowserKeys);
	reader.ReadText(browser, "Folder", [&state] (FStringView Folder)
	{
		if (!Folder.IsEmpty() && Folder != kAllFolders && !IsWellFormedMountPath(Folder))
		{
			return false;
		}
		state.Folder = FString(Folder);
		return true;
	});
	if (const reflect::HDataNode size = reader.Find(browser, "TileSize"); size.IsValid())
	{
		// Asked this way a NaN is none either.
		if (const std::optional<double> value = size.AsDouble();
			value.has_value() && *value >= kMinStoredTileSize && *value <= kMaxStoredTileSize)
		{
			state.TileSize = static_cast<float>(*value);
		}
		else
		{
			reader.Ignore("TileSize makes no sense");
		}
	}
	reader.ReadText(browser, "Sort", [&state] (FStringView Column)
	{
		state.SortColumn = FString(Column);
		return true;
	});
	reader.ReadFlag(browser, "Descending", state.bSortDescending);
	reader.ReadTexts(reader.Find(browser, "Expanded"), "Expanded", [&state] (FStringView Folder)
	{
		if (!IsWellFormedMountPath(Folder) || state.ExpandedFolders.size() == kMaxFolders)
		{
			return false;
		}
		state.ExpandedFolders.emplace_back(Folder);
		return true;
	});

	const reflect::HDataNode recent = reader.Find(root, "Recent");
	if (recent.IsValid() && !recent.IsMap())
	{
		reader.Ignore("Recent is not a map");
	}
	for (uint32 i = 0u; recent.IsMap() && i < recent.GetCount(); ++i)
	{
		if (state.Recent.size() == kMaxRecentTypes)
		{
			reader.Ignore("Recent has too many types");
			break;
		}
		RecentAssets_D assets { FString(recent.GetKey(i)), {} };
		reader.ReadTexts(recent.GetValue(i), "Recent", [&assets] (FStringView Text)
		{
			const SAssetId id = ParseId(Text);
			if (!id.IsValid() || assets.Assets.size() == kMaxRecentAssets
				|| std::ranges::find(assets.Assets, id) != assets.Assets.end())
			{
				return false;
			}
			assets.Assets.push_back(id);
			return true;
		});
		if (!assets.Assets.empty())
		{
			state.Recent.push_back(std::move(assets));
		}
	}
	// A person or a merge may have left them in another order than they are written in.
	std::ranges::sort(state.Recent, {}, [] (const RecentAssets_D& Known) { return Known.Type.View(); });

	static constexpr FStringLiteral kCsvKeys[] = { "Delimiter", "DecimalSign", "ForExcel" };
	const reflect::HDataNode csv = reader.Find(root, "Csv");
	reader.CheckKeys(csv, "Csv", kCsvKeys);
	reader.ReadText(csv, "Delimiter", [&state] (FStringView Sign)
	{
		if (Sign != FStringView(",") && Sign != FStringView(";") && Sign != FStringView("\t"))
		{
			return false;
		}
		state.CsvDelimiter = Sign.GetData()[0];
		return true;
	});
	reader.ReadText(csv, "DecimalSign", [&state] (FStringView Sign)
	{
		if (Sign != FStringView(".") && Sign != FStringView(","))
		{
			return false;
		}
		state.CsvDecimalSign = Sign.GetData()[0];
		return true;
	});
	reader.ReadFlag(csv, "ForExcel", state.bCsvForExcel);

	const reflect::HDataNode panels = reader.Find(root, "Panels");
	if (panels.IsValid() && !panels.IsMap())
	{
		reader.Ignore("Panels is not a map");
	}
	for (uint32 i = 0u; panels.IsMap() && i < panels.GetCount(); ++i)
	{
		const std::optional<bool> bOpen = panels.GetValue(i).AsBool();
		if (!bOpen.has_value() || panels.GetKey(i).IsEmpty() || state.Panels.size() == kMaxPanels)
		{
			reader.Ignore("Panels has an entry that makes no sense");
			continue;
		}
		NotePanel(state, panels.GetKey(i), *bOpen);
	}
	result.Problem = reader.GetProblem();
	return result;
}


// The writes, one at a time and never an older one after a newer one.
struct EditorAssetStateFile_T::Writer_T
{
	explicit Writer_T (std::filesystem::path InPath)
		: Path(std::move(InPath))
	{}

	void Write (uint64 Number, FStringView Text)
	{
		const std::scoped_lock lock(Mutex);
		if (Number <= LastNumber)
		{
			return;
		}
		LastNumber = Number;
		// No text at all: the state has none. What the file says is better than nothing.
		FString error = "it cannot be written as YAML";
		if ((Text.IsEmpty() || !platform::WriteFileAtomic(Path, Text, true, &error)) && !std::exchange(bFailed, true))
		{
			log::Warning("editor", "what the asset panels remember is not saved: {}", error);
		}
	}

	const std::filesystem::path Path;

private:
	std::mutex Mutex;
	uint64 LastNumber = 0u;
	bool bFailed = false;   // said once
};


EditorAssetStateFile_T::EditorAssetStateFile_T (jobs::CWorkerPool* InPool)
	: Pool(InPool)
{}

EditorAssetStateFile_T::~EditorAssetStateFile_T () = default;

EditorAssetState_D EditorAssetStateFile_T::Load (std::filesystem::path Path)
{
	EditorAssetStateText_D read;
	FString error;
	std::error_code ec;
	if (const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(Path, &error))
	{
		read = ParseEditorAssetState(
			FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())));
		if (!read.Problem.IsEmpty())
		{
			log::Warning("editor", "{}: {}; ignored", FString::FromPath(Path), read.Problem);
		}
	}
	else if (std::filesystem::exists(Path, ec) || ec)
	{
		// What it says is still wanted: the next start may read it.
		log::Warning(
			"editor", "{}: {}; the asset panels start afresh and remember nothing of this run", FString::FromPath(Path),
			error);
		return {};
	}
	if (!read.bNewer)
	{
		Written = read.State;
		Writer = std::make_shared<Writer_T>(std::move(Path));
	}
	return read.State;
}

void EditorAssetStateFile_T::Update (const EditorAssetState_D& State, double Now)
{
	if (Writer != nullptr && Now >= NextWrite && State != Written)
	{
		NextWrite = Now + kWriteInterval;
		Write(State, false);
	}
}

void EditorAssetStateFile_T::Flush (const EditorAssetState_D& State)
{
	// The last one again even when it was given to a worker, which may not have come to it.
	if (Writer != nullptr && (State != Written || WriteCount != 0u))
	{
		Write(State, true);
	}
}

void EditorAssetStateFile_T::Write (const EditorAssetState_D& State, bool bNow)
{
	Written = State;
	const uint64 number = ++WriteCount;
	if (bNow || Pool == nullptr)
	{
		Writer->Write(number, EmitEditorAssetState(State));
		return;
	}
	Pool->Submit(
		jobs::EWorkPriority::Low, jobs::NoCancelGroup,
		[writer = Writer, text = EmitEditorAssetState(State), number] { writer->Write(number, text); });
}
}
#endif
