// Input action maps in use (Input/InputMapEvaluator.h; AssetManager-Design §14.4), over map and action assets the streamable
// manager loaded from the chunks the DataAsset builder writes. Invariants:
// - 200 random maps over 2,000 frames of random device input give, action by action name, the states the version 1 class
//   CInputActionMap gives for the same bindings, bit for bit (dead zones, scales, modifiers, every device, pads that come and
//   go), whatever the order the old file held them in;
// - the fly camera flies the same way with the migrated map as with the old file: 300 scripted frames, bit for bit; and the
//   Demo template's documents, whose actions say their kinds where the migrated map overrides them, give the migrated ones'
//   states over 2,000 frames of random input;
// - no device releases every action, no map has none, a binding that does not parse counts for nothing, an override decides
//   over the action's kind, two evaluators of one map keep their own states;
// - an edited map or an edited action takes effect at the next Evaluate; an action held through that, or through SetMap,
//   stays held, with no press and no release, also while the new map still loads, unless the device goes meanwhile or that
//   map fails;
// - a map made in code and registered (CAssetManager::RegisterTransient) gives the states of a file with the same entries,
//   keeps its actions loaded and follows their edits.
#include <gtest/gtest.h>

#include <bit>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <random>
#include <span>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Types/DataTypesTestTypes.h"
#include "Input/FlyInputFiles.h"

#include "EnginePaths.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Graphics/Camera.h"
#include "Graphics/FlyCamera.h"
#include "Input/InputActionData.h"
#include "Input/InputActions.h"
#include "Input/InputBindingText.h"
#include "Input/InputMapEvaluator.h"
#include "Input/InputSystem.h"
#include "Input/PlatformInput.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::input;


namespace
{
constexpr WindowId TestWindow = 42u;

// ---------------- The device ----------------

template <typename TData>
TData MakeEvent (EInputDeviceType DeviceType = EInputDeviceType::Unknown, DeviceId Device = InvalidDeviceId)
{
	TData data;
	data.Header.Window = TestWindow;
	data.Header.DeviceType = DeviceType;
	data.Header.Device = Device;
	return data;
}

void SendKey (KeyCode Key, bool bDown)
{
	SKeyboardEventData data = MakeEvent<SKeyboardEventData>();
	data.Key = Key;
	data.Action = bDown ? EInputAction::Pressed : EInputAction::Released;
	CPlatformInputQueue::Enqueue(data);
}

void SendMouseButton (EMouseButton Button, bool bDown)
{
	SMouseButtonEventData data = MakeEvent<SMouseButtonEventData>();
	data.Button = Button;
	data.Action = bDown ? EInputAction::Pressed : EInputAction::Released;
	CPlatformInputQueue::Enqueue(data);
}

void SendPad (uint8 Pad, bool bConnected)
{
	SDeviceConnectionEventData data = MakeEvent<SDeviceConnectionEventData>(EInputDeviceType::Gamepad, Pad);
	data.State = bConnected ? EDeviceConnectionState::Connected : EDeviceConnectionState::Disconnected;
	CPlatformInputQueue::Enqueue(data);
}

void SendPadButton (uint8 Pad, EGamepadButton Button, bool bDown)
{
	SGamepadButtonEventData data = MakeEvent<SGamepadButtonEventData>(EInputDeviceType::Gamepad, Pad);
	data.Button = Button;
	data.Action = bDown ? EInputAction::Pressed : EInputAction::Released;
	CPlatformInputQueue::Enqueue(data);
}

void SendPadAxis (uint8 Pad, EGamepadAxis Axis, float Value)
{
	SGamepadAxisEventData data = MakeEvent<SGamepadAxisEventData>(EInputDeviceType::Gamepad, Pad);
	data.Axis = Axis;
	data.Value = Value;
	CPlatformInputQueue::Enqueue(data);
}

// A device of the test's own: what another test queued is dropped.
struct SDevice
{
	SDevice ()
	{
		System.Clear();
		System.SetDefaultWindow(TestWindow);
	}
	~SDevice () { System.Clear(); }

	// One frame after the events sent since the last.
	const CInputSystem* Tick ()
	{
		System.Update(1.0f / 60.0f);
		return &System;
	}

	CInputSystem System;
};


// ---------------- The assets ----------------

FString ActionDocument (EInputActionKind Kind)
{
	return FString::Format("$type: frt.InputAction\n$version: 2\nKind: {}\n", enum_::ToString(Kind));
}

// One entry of a map's document: `Name` over the action asset TestGuid(Action).
FString MapEntry (FStringView Name, uint32 Action, std::initializer_list<FStringView> Bindings, std::optional<EInputActionKind> Override = std::nullopt)
{
	FString text = FString::Format("  {}:\n    Action: {{ $asset: {} }}\n", Name, test::TestGuid(Action).ToString());
	if (Override.has_value())
	{
		text.AppendFormat("    KindOverride: {}\n", enum_::ToString(*Override));
	}
	text += "    Bindings:\n";
	for (const FStringView binding : Bindings)
	{
		text.AppendFormat("      - \"{}\"\n", binding);
	}
	return text;
}

FString MapDocument (std::initializer_list<FString> Entries)
{
	FString text("$type: frt.InputActionMap\n$version: 2\nActions:\n");
	for (const FString& entry : Entries)
	{
		text += entry;
	}
	return text;
}

/**
 * The streamable manager's test world over Core's own asset types, with input documents as its assets: each built by the
 * DataAsset builder and loaded as the game loads it. The world's catalog says what a map needs (its actions, loaded with it).
 */
class CInputWorld
{
public:
	CInputWorld ()
		: World(MakeDesc())
	{}

	// Document as the asset Id; a map's actions among Needs.
	void Add (const SGuid& Guid, FStringView Document, std::span<const SAssetId64> Needs = {})
	{
		const reflect::SCoreTypeIds& core = reflect::core_types::Get();
		const bool bMap = Document.StartsWith("$type: frt.InputActionMap");
		const reflect::TypeId type = bMap ? core.InputActionMap : core.InputAction;
		const EAssetTypeIndex assetType = bMap ? EAssetTypeIndex::InputActionMap : EAssetTypeIndex::InputAction;
		const SAssetId asset { Guid, 0u };
		const SAssetId64 id = MakeAssetId64(asset);
		World.Catalog.Add(asset, assetType, type, FString::Format("/Project/Input/{}.frt", Guid.ToString()));
		World.AddChunks(id, { Build(Document, Guid, type) });
		for (const SAssetId64 need : Needs)
		{
			World.Catalog.AddHardDependency(id, need);
		}
	}

	void AddAction (uint32 N, EInputActionKind Kind) { Add(test::TestGuid(N), ActionDocument(Kind)); }
	void AddMap (uint32 N, FStringView Document, std::initializer_list<uint32> Actions)
	{
		std::vector<SAssetId64> needs;
		for (const uint32 action : Actions)
		{
			needs.push_back(test::TestId(action));
		}
		Add(test::TestGuid(N), Document, needs);
	}

	template <typename T = SInputActionMapData>
	[[nodiscard]] TAssetPtr<T> Load (SAssetId64 Id)
	{
		const SLoadingPhaseScope phase = World.Get().BeginLoadingPhase("an input document");
		TAssetPtr<T> asset = World.Get().LoadNow(TSoftAssetRef<T> { Id });
		EXPECT_TRUE(asset.IsReady()) << FString(World.Table.GetErrorText(asset.GetSlot())).CStr();
		World.Pump();
		return asset;
	}
	[[nodiscard]] TAssetPtr<SInputActionMapData> LoadMap (uint32 N) { return Load(test::TestId(N)); }

	// The asset N asked for and not loaded yet: the next Pumps load it. Its request stays in OutRequest.
	[[nodiscard]] TAssetPtr<SInputActionMapData> BeginLoadMap (uint32 N, CStreamableHandle& OutRequest)
	{
		const SAssetId64 id = test::TestId(N);
		OutRequest = World.Get().Request(std::span<const SAssetId64>(&id, 1u));
		return TAssetPtr<SInputActionMapData>::FromSlot(OutRequest.GetSlot());
	}

	// The asset N saved again as Document: published, reloaded and swapped in. Whoever holds it is told by its version alone.
	void Edit (uint32 N, FStringView Document)
	{
		const SAssetId64 id = test::TestId(N);
		const uint32 before = assets::detail::GetContentVersion(World.Table.Find(id));
		const reflect::SCoreTypeIds& core = reflect::core_types::Get();
		World.SetChunks(id, { Build(Document, test::TestGuid(N), Document.StartsWith("$type: frt.InputActionMap") ? core.InputActionMap : core.InputAction) });
		World.Republish(id);
		World.Catalog.MarkChanged(id);
		ASSERT_TRUE(test::WaitUntil([&]
		{
			World.Pump();
			return assets::detail::GetContentVersion(World.Table.Find(id)) != before;
		})) << "the edited asset was not reloaded";
	}

	test::CStreamableTestWorld World;

private:
	static test::SStreamableWorldDesc MakeDesc ()
	{
		test::SStreamableWorldDesc desc;
		desc.Name = "Ввід 输入";
		desc.AssetTypes = &CAssetTypeRegistry::Get();
		return desc;
	}

	static FString Build (FStringView Document, const SGuid& Guid, reflect::TypeId Type)
	{
		test::datatypes::CFakeBuildContext context(Document, "/Project/Input/Файл.frt", Guid, Type);
		const std::optional<std::vector<uint8>> header = test::datatypes::BuildHeader(GetDataAssetBuilder(), context);
		EXPECT_TRUE(header.has_value()) << context.Describe().CStr() << FString(Document).CStr();
		return header.has_value() ? FString(reinterpret_cast<const char*>(header->data()), header->size()) : FString();
	}
};


// ---------------- States ----------------

struct SStateBits
{
	bool bDown = false;
	bool bPressed = false;
	bool bReleased = false;
	uint32 Value = 0u;

	[[nodiscard]] bool operator== (const SStateBits& Other) const = default;
};

SStateBits BitsOf (const SInputActionState* State)
{
	return State != nullptr ? SStateBits { State->bDown, State->bPressed, State->bReleased, std::bit_cast<uint32>(State->Value) }
		: SStateBits { true, true, true, 0xDEADu };
}

void PrintTo (const SStateBits& Bits, std::ostream* Out)
{
	*Out << "{ down " << Bits.bDown << ", pressed " << Bits.bPressed << ", released " << Bits.bReleased << ", value "
		<< std::bit_cast<float>(Bits.Value) << " }";
}

constexpr SStateBits Up {};
constexpr SStateBits Released { false, false, true, 0u };
constexpr SStateBits JustPressed { true, true, false, 0x3F800000u };   // 1.0f
constexpr SStateBits HeldDown { true, false, false, 0x3F800000u };


// ---------------- Random maps ----------------

template <typename T>
T Pick (std::mt19937& Random, std::initializer_list<T> Values)
{
	return Values.begin()[std::uniform_int_distribution<size_t>(0u, Values.size() - 1u)(Random)];
}

constexpr std::initializer_list<KeyCode> TestKeys = { KeyCode::A, KeyCode::W, KeyCode::S, KeyCode::D, KeyCode::Digit1, KeyCode::Space, KeyCode::F11,
	KeyCode::ArrowUp };
constexpr std::initializer_list<KeyCode> ModifierKeys = { KeyCode::LeftShift, KeyCode::RightShift, KeyCode::LeftCtrl, KeyCode::RightCtrl, KeyCode::LeftAlt,
	KeyCode::RightAlt, KeyCode::LeftMeta, KeyCode::RightMeta, KeyCode::CapsLock, KeyCode::NumLock };

SInputBinding MakeRandomBinding (std::mt19937& Random)
{
	const auto chance = [&] (int Percent) { return std::uniform_int_distribution<int>(0, 99)(Random) < Percent; };
	SInputBinding binding;
	binding.Type = Pick(Random, { EInputBindingType::Key, EInputBindingType::Key, EInputBindingType::MouseButton, EInputBindingType::GamepadButton,
		EInputBindingType::GamepadAxis, EInputBindingType::GamepadAxis });
	switch (binding.Type)
	{
		case EInputBindingType::Key: binding.Key = Pick(Random, TestKeys);
			break;
		case EInputBindingType::MouseButton: binding.MouseButton = static_cast<EMouseButton>(std::uniform_int_distribution<int>(0, int(MouseButtonCount) - 1)(Random));
			break;
		case EInputBindingType::GamepadButton: binding.GamepadButton = Pick(Random, { EGamepadButton::A, EGamepadButton::Start, EGamepadButton::DpadLeft });
			break;
		default: binding.GamepadAxis = static_cast<EGamepadAxis>(std::uniform_int_distribution<int>(0, int(GamepadAxisCount) - 1)(Random));
			break;
	}
	if (binding.Type == EInputBindingType::GamepadButton || binding.Type == EInputBindingType::GamepadAxis)
	{
		binding.GamepadIndex = chance(30) ? 1u : 0u;
	}
	if (chance(20))
	{
		binding.Modifiers = Pick(Random, { EInputModifier::Shift, EInputModifier::Ctrl, EInputModifier::Alt, EInputModifier::Super, EInputModifier::CapsLock,
			EInputModifier::NumLock });
		if (chance(30))
		{
			binding.Modifiers += EInputModifier::Shift;
		}
	}
	binding.Scale = chance(50) ? Pick(Random, { 1.0f, -1.0f, 0.5f, 0.0f }) : std::uniform_real_distribution<float>(-2.5f, 2.5f)(Random);
	if (binding.Type == EInputBindingType::GamepadAxis && chance(70))
	{
		binding.Deadzone = std::uniform_real_distribution<float>(0.0f, 0.6f)(Random);
	}
	return binding;
}

// A frame's random events: keys, buttons and sticks change now and then, and a pad is unplugged or comes back rarely.
void SendRandomFrame (std::mt19937& Random)
{
	const auto chance = [&] (int Percent) { return std::uniform_int_distribution<int>(0, 99)(Random) < Percent; };
	for (const KeyCode key : TestKeys)
	{
		if (chance(12))
		{
			SendKey(key, chance(50));
		}
	}
	for (const KeyCode key : ModifierKeys)
	{
		if (chance(8))
		{
			SendKey(key, chance(50));
		}
	}
	for (int button = 0; button < int(MouseButtonCount); ++button)
	{
		if (chance(10))
		{
			SendMouseButton(static_cast<EMouseButton>(button), chance(50));
		}
	}
	for (uint8 pad = 0u; pad < 2u; ++pad)
	{
		if (chance(3))
		{
			SendPad(pad, chance(80));
		}
		for (const EGamepadButton button : { EGamepadButton::A, EGamepadButton::Start, EGamepadButton::DpadLeft })
		{
			if (chance(10))
			{
				SendPadButton(pad, button, chance(50));
			}
		}
		for (int axis = 0; axis < int(GamepadAxisCount); ++axis)
		{
			if (chance(25))
			{
				SendPadAxis(pad, static_cast<EGamepadAxis>(axis), chance(20) ? 0.0f : std::uniform_real_distribution<float>(-1.0f, 1.0f)(Random));
			}
		}
	}
}

// An old map of Text, read from a file as its class reads one.
void LoadOldMap (CInputActionMap& Map, FStringView Text)
{
	const std::filesystem::path path = std::filesystem::temp_directory_path()
		/ FString::Format("FrtInputMapEvaluatorTest Тест {}.frtinputmap", GetCurrentProcessId()).ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(path, Text.AsBytes()));
	EXPECT_TRUE(Map.LoadFromFile(path));
	std::error_code ec;
	std::filesystem::remove(path, ec);
}
}


TEST(InputMapEvaluatorTest, RandomMapsGiveTheVersionOneClassesStatesBitForBit)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 MapCount = 200u;
	constexpr uint32 FrameCount = 2000u;
	constexpr uint32 FirstMap = 1000u;
	constexpr uint32 ActionAssets = 8u;
	constexpr FStringLiteral names[] = { "IA_Fire", "IA_Jump", "IA_Look", "IA_Move", "Стрибок", "ia_fire", "IA_Use Item", "Z" };
	std::mt19937 random(20261223u);

	CInputWorld world;
	std::vector<EInputActionKind> kinds;
	for (uint32 i = 0u; i < ActionAssets; ++i)
	{
		kinds.push_back(Pick(random, { EInputActionKind::Button, EInputActionKind::Axis }));
		world.AddAction(i, kinds.back());
	}

	struct SPair
	{
		std::unique_ptr<CInputActionMap> Old;
		CInputMapEvaluator New;
		std::vector<FString> Names;
	};
	std::vector<SPair> pairs;
	uint32 overrides = 0u;
	for (uint32 m = 0u; m < MapCount; ++m)
	{
		// The document's entries by name, the old file's in a random order.
		std::map<FString, FString> entries;
		std::vector<std::pair<FString, FString>> blocks;
		std::vector<SAssetId64> needs;
		const uint32 count = std::uniform_int_distribution<uint32>(1u, 6u)(random);
		while (entries.size() < count)
		{
			const FString name = names[std::uniform_int_distribution<size_t>(0u, std::size(names) - 1u)(random)];
			if (entries.contains(name))
			{
				continue;
			}
			const uint32 action = std::uniform_int_distribution<uint32>(0u, ActionAssets - 1u)(random);
			const EInputActionKind kind = Pick(random, { EInputActionKind::Button, EInputActionKind::Axis });
			FString entry = FString::Format("  \"{}\":\n    Action: {{ $asset: {} }}\n", name, test::TestGuid(action).ToString());
			FString block = FString::Format("action: {}\ntype: {}\n", name, enum_::ToString(kind));
			if (kind != kinds[action])
			{
				entry.AppendFormat("    KindOverride: {}\n", enum_::ToString(kind));
				++overrides;
			}
			const uint32 bindings = std::uniform_int_distribution<uint32>(0u, 5u)(random);
			for (uint32 b = 0u; b < bindings; ++b)
			{
				const FString text = FormatInputBinding(MakeRandomBinding(random));
				entry.AppendFormat("{}      - \"{}\"\n", b == 0u ? FStringView("    Bindings:\n") : FStringView(), text);
				block.AppendFormat("bind: {}\n", text);
			}
			entries.emplace(name, entry);
			blocks.emplace_back(name, block);
			needs.push_back(test::TestId(action));
		}
		std::shuffle(blocks.begin(), blocks.end(), random);
		FString document("$type: frt.InputActionMap\n$version: 2\nActions:\n");
		for (const auto& [name, entry] : entries)
		{
			document += entry;
		}
		FString old("version: 1\n");
		SPair& pair = pairs.emplace_back();
		for (const auto& [name, block] : blocks)
		{
			old += block;
			pair.Names.push_back(name);
		}
		pair.Old = std::make_unique<CInputActionMap>();
		ASSERT_NO_FATAL_FAILURE(LoadOldMap(*pair.Old, old));
		ASSERT_EQ(pair.Old->GetActions().Count(), count);
		world.Add(test::TestGuid(FirstMap + m), document, needs);
		pair.New.SetMap(world.LoadMap(FirstMap + m));
	}
	EXPECT_GT(overrides, MapCount / 2u);

	SDevice device;
	SendPad(0u, true);
	uint64 compared = 0u;
	uint64 presses = 0u;
	uint64 fractions = 0u;
	for (uint32 frame = 0u; frame < FrameCount; ++frame)
	{
		SendRandomFrame(random);
		const CInputSystem* const input = device.Tick();
		for (uint32 m = 0u; m < MapCount; ++m)
		{
			SPair& pair = pairs[m];
			pair.Old->Evaluate(*input);
			pair.New.Evaluate(input);
			ASSERT_EQ(pair.New.GetActionStates().size(), pair.Names.size());
			for (const FString& name : pair.Names)
			{
				const SInputActionState* const old = static_cast<const CInputActionMap&>(*pair.Old).FindActionState(name);
				ASSERT_NE(old, nullptr) << name.CStr();
				ASSERT_EQ(BitsOf(pair.New.FindActionState(name)), BitsOf(old)) << "map " << m << ", frame " << frame << ", " << name.CStr();
				++compared;
				presses += old->bPressed ? 1u : 0u;
				fractions += old->Value != 0.0f && std::abs(old->Value) != 1.0f ? 1u : 0u;
			}
		}
	}
	// The input did something: presses, and values between the clamps.
	EXPECT_GT(compared, 1'000'000u);
	EXPECT_GT(presses, compared / 100u);
	EXPECT_GT(fractions, compared / 100u);
}


// The camera's values; its matrix is a cache of them, and its padding is nobody's.
std::vector<uint32> BitsOf (const graphics::CCamera& Camera)
{
	std::vector<uint32> bits;
	for (const Vector3f& vector : { Camera.Transform.GetTranslation(), Camera.Transform.GetRotation(), Camera.Transform.GetScale() })
	{
		for (const float value : { vector.x, vector.y, vector.z })
		{
			bits.push_back(std::bit_cast<uint32>(value));
		}
	}
	for (const float value : { Camera.FieldOfViewY, Camera.NearZ, Camera.MovementSpeed, Camera.RotationSpeed })
	{
		bits.push_back(std::bit_cast<uint32>(value));
	}
	return bits;
}

TEST(InputMapEvaluatorTest, TheFlyCameraFliesTheSameWayWithTheMigratedMapAsWithTheOldFile)
{
	FRT_TEST_MEMORY_POOL();
	namespace fly = test::flyinput;
	CInputWorld world;
	std::vector<SAssetId64> actions;
	for (const fly::SFlyInputFile& action : fly::Actions)
	{
		const SGuid guid = *SGuid::Parse(action.Guid);
		world.Add(guid, action.Document);
		actions.push_back(MakeAssetId64(SAssetId { guid, 0u }));
	}
	const SGuid mapGuid = *SGuid::Parse(fly::Map.Guid);
	world.Add(mapGuid, fly::Map.Document, actions);
	CInputMapEvaluator input { world.Load(MakeAssetId64(SAssetId { mapGuid, 0u })) };
	CInputActionMap old;
	ASSERT_NO_FATAL_FAILURE(LoadOldMap(old, fly::Map.Text));

	// What ReadFlyCameraInput reads of the old class, of the evaluator.
	const auto readNew = [&] (const CInputSystem& Device, const Vector2f& Look)
	{
		const auto value = [&] (FStringView Name) { const SInputActionState* state = input.FindActionState(Name); return state != nullptr ? state->Value : 0.0f; };
		graphics::SFlyCameraInput out;
		const SInputActionState* const enable = input.FindActionState("IA_EnableMove");
		out.bActive = enable != nullptr && enable->bDown;
		if (out.bActive)
		{
			out.LookDelta = Look;
			out.Move = Vector3f::ForwardVector * value("IA_MoveForward") + Vector3f::LeftVector * value("IA_MoveLeft") + Vector3f::UpVector * value("IA_MoveUp");
			out.Wheel = Device.GetMouseWheelDelta();
		}
		return out;
	};

	struct SScripted
	{
		uint32 Frame;
		KeyCode Key;
		bool bDown;
	};
	constexpr SScripted script[] = {
		{ 5u, KeyCode::W, true },   // before the button: moves nothing yet
		{ 60u, KeyCode::A, true }, { 90u, KeyCode::W, false }, { 100u, KeyCode::S, true }, { 120u, KeyCode::A, false }, { 121u, KeyCode::D, true },
		{ 150u, KeyCode::Space, true }, { 170u, KeyCode::LeftCtrl, true }, { 180u, KeyCode::Space, false }, { 200u, KeyCode::LeftCtrl, false },
		{ 230u, KeyCode::S, false }, { 240u, KeyCode::RightCtrl, true }, { 280u, KeyCode::RightCtrl, false }, { 285u, KeyCode::D, false },
	};
	SDevice device;
	graphics::CCamera oldCamera;
	graphics::CCamera newCamera;
	const graphics::CCamera still;
	uint32 active = 0u;
	for (uint32 frame = 0u; frame < 300u; ++frame)
	{
		for (const SScripted& event : script)
		{
			if (event.Frame == frame)
			{
				SendKey(event.Key, event.bDown);
			}
		}
		if (frame == 20u || frame == 215u || frame == 210u || frame == 290u)
		{
			SendMouseButton(EMouseButton::Right, frame == 20u || frame == 215u);
		}
		SMouseMoveEventData move = MakeEvent<SMouseMoveEventData>();
		move.Delta = Vector2f(static_cast<float>(frame % 7u) - 3.0f, static_cast<float>(frame % 5u) - 1.5f);
		CPlatformInputQueue::Enqueue(move);
		if (frame % 40u == 25u)
		{
			SMouseWheelEventData wheel = MakeEvent<SMouseWheelEventData>();
			wheel.Delta = frame < 150u ? 1.0f : -0.5f;
			CPlatformInputQueue::Enqueue(wheel);
		}
		const CInputSystem* const system = device.Tick();
		const Vector2f look = system->GetMouseDelta();
		old.Evaluate(*system);
		input.Evaluate(system);
		const graphics::SFlyCameraInput oldInput = graphics::ReadFlyCameraInput(old, *system, look);
		const graphics::SFlyCameraInput newInput = readNew(*system, look);
		active += oldInput.bActive ? 1u : 0u;
		graphics::UpdateFlyCamera(oldCamera, oldInput, 1.0f / 60.0f, 16.0f / 9.0f);
		graphics::UpdateFlyCamera(newCamera, newInput, 1.0f / 60.0f, 16.0f / 9.0f);
		ASSERT_EQ(BitsOf(newCamera), BitsOf(oldCamera)) << "frame " << frame;
	}
	EXPECT_EQ(active, (210u - 20u) + (290u - 215u));
	EXPECT_GT((newCamera.Transform.GetTranslation() - still.Transform.GetTranslation()).Size(), 1.0f) << "the camera moved";
	EXPECT_GT((newCamera.Transform.GetRotation() - still.Transform.GetRotation()).Size(), 0.1f) << "and turned";
	EXPECT_NE(newCamera.MovementSpeed, still.MovementSpeed);
}

TEST(InputMapEvaluatorTest, TheDemosDocumentsGiveTheMigratedOnesStatesWithoutTheirOverrides)
{
	FRT_TEST_MEMORY_POOL();
	namespace fly = test::flyinput;
	const auto readDemos = [] (const fly::SFlyInputFile& File)
	{
		const std::optional<FString> text = platform::ReadFileText(paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Input"
			/ FString::Format("{}.frt", File.Name).ToPath());
		EXPECT_TRUE(text.has_value()) << FString(File.Name).CStr();
		return text.value_or(FString());
	};
	const auto readMigrated = [] (const fly::SFlyInputFile& File) { return FString(File.Document); };
	ASSERT_TRUE(readMigrated(fly::Map).Contains("KindOverride: Axis"));
	EXPECT_FALSE(readDemos(fly::Map).Contains("KindOverride")) << "each action says its own kind";

	// Every action's state of every frame, one after another. A world at a time: it holds the process's slot table.
	constexpr uint32 frameCount = 2'000u;
	const auto evaluate = [] (FString (*Read) (const fly::SFlyInputFile&))
	{
		CInputWorld world;
		std::vector<SAssetId64> actions;
		for (const fly::SFlyInputFile& action : fly::Actions)
		{
			const SGuid guid = *SGuid::Parse(action.Guid);
			world.Add(guid, Read(action));
			actions.push_back(MakeAssetId64(SAssetId { guid, 0u }));
		}
		const SGuid mapGuid = *SGuid::Parse(fly::Map.Guid);
		world.Add(mapGuid, Read(fly::Map), actions);
		CInputMapEvaluator input { world.Load(MakeAssetId64(SAssetId { mapGuid, 0u })) };
		std::mt19937 random(20261224u);   // the same events each time
		SDevice device;
		std::vector<SStateBits> states;
		for (uint32 frame = 0u; frame < frameCount; ++frame)
		{
			SendRandomFrame(random);
			input.Evaluate(device.Tick());
			for (const fly::SFlyInputFile& action : fly::Actions)
			{
				states.push_back(BitsOf(input.FindActionState(action.Name)));
			}
		}
		return states;
	};
	const std::vector<SStateBits> migrated = evaluate(readMigrated);
	const std::vector<SStateBits> demos = evaluate(readDemos);
	ASSERT_EQ(migrated.size(), frameCount * std::size(fly::Actions));
	ASSERT_EQ(demos.size(), migrated.size());
	uint32 backwards = 0u;
	for (size_t i = 0u; i < migrated.size(); ++i)
	{
		ASSERT_EQ(demos[i], migrated[i]) << "frame " << i / std::size(fly::Actions) << ", " << FString(fly::Actions[i % std::size(fly::Actions)].Name).CStr();
		backwards += std::bit_cast<float>(migrated[i].Value) < 0.0f ? 1u : 0u;
	}
	EXPECT_GT(backwards, 500u) << "an axis goes both ways, a button does not";
}


TEST(InputMapEvaluatorTest, NoMapHasNoActionsAndNoDeviceReleasesThemAll)
{
	FRT_TEST_MEMORY_POOL();
	SDevice device;
	SendKey(KeyCode::W, true);
	CInputMapEvaluator none;
	none.Evaluate(device.Tick());
	EXPECT_EQ(none.FindActionState("IA_Fire"), nullptr);
	EXPECT_TRUE(none.GetActionStates().empty());
	none.Evaluate(nullptr);
	EXPECT_FALSE(none.GetMap().IsValid());

	CInputWorld world;
	world.AddAction(1u, EInputActionKind::Button);
	world.AddAction(2u, EInputActionKind::Axis);
	world.AddMap(10u, MapDocument({ MapEntry("IA_Fire", 1u, { "Key W" }), MapEntry("IA_Move", 2u, { "Key W scale=0.5" }) }), { 1u, 2u });
	CInputMapEvaluator input { world.LoadMap(10u) };
	EXPECT_EQ(input.FindActionState("IA_Nothing"), nullptr);
	EXPECT_EQ(input.FindActionState("ia_fire"), nullptr) << "a name is the entry's, letter case included";

	input.Evaluate(&device.System);
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), JustPressed);
	EXPECT_EQ(input.FindActionState("IA_Move")->Value, 0.5f);
	input.Evaluate(nullptr);
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), Released);
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Move")), Released);
	input.Evaluate(nullptr);
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), Up);

	input.SetMap({});
	EXPECT_EQ(input.FindActionState("IA_Fire"), nullptr);
	input.Evaluate(&device.System);
	EXPECT_TRUE(input.GetActionStates().empty());
}


TEST(InputMapEvaluatorTest, AnActionHeldThroughAReloadOrAnotherMapStaysHeld)
{
	FRT_TEST_MEMORY_POOL();
	CInputWorld world;
	world.AddAction(1u, EInputActionKind::Button);
	world.AddAction(2u, EInputActionKind::Button);
	world.AddMap(10u, MapDocument({ MapEntry("IA_Fire", 1u, { "Key W" }), MapEntry("IA_Jump", 2u, { "Key Space" }) }), { 1u, 2u });
	world.AddMap(11u, MapDocument({ MapEntry("IA_Fire", 1u, { "Key S" }) }), { 1u });
	CInputMapEvaluator input { world.LoadMap(10u) };
	const TAssetPtr<SInputActionMapData> other = world.LoadMap(11u);

	SDevice device;
	SendKey(KeyCode::W, true);
	SendKey(KeyCode::S, true);
	SendKey(KeyCode::Space, true);
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), JustPressed);
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Jump")), JustPressed);

	// The map's file is saved with another key for IA_Fire, which is down too: it was held and is held.
	ASSERT_NO_FATAL_FAILURE(world.Edit(10u, MapDocument({ MapEntry("IA_Fire", 1u, { "Key S" }), MapEntry("IA_Jump", 2u, { "Key D" }) })));
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), HeldDown) << "neither pressed nor released";
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Jump")), Released) << "its new key is up";

	// Another map with the action: still held. Back again, with IA_Jump, whose key went down meanwhile: that is a press.
	const TAssetPtr<SInputActionMapData> first = input.GetMap();
	input.SetMap(other);
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), HeldDown);
	EXPECT_EQ(input.FindActionState("IA_Jump"), nullptr);
	SendKey(KeyCode::D, true);
	input.SetMap(first);
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), HeldDown);
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Jump")), JustPressed);

	// No map in between: what it held is over, so the action is pressed again under the next.
	input.SetMap({});
	input.SetMap(first);
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), JustPressed);
}


// While the next map loads there are no actions, so what was held is only remembered: until that map is there, or until
// something ends it - no device, or a map that will never come.
TEST(InputMapEvaluatorTest, AnActionHeldWhileTheNextMapLoadsStaysHeldUntilTheDeviceGoesOrTheMapFails)
{
	FRT_TEST_MEMORY_POOL();
	CInputWorld world;
	world.AddAction(1u, EInputActionKind::Button);
	constexpr uint32 maps[] = { 10u, 11u, 12u, 13u };
	for (const uint32 map : maps)
	{
		world.AddMap(map, MapDocument({ MapEntry("IA_Fire", 1u, { "Key W" }) }), { 1u });
	}
	constexpr uint32 broken = 14u;
	world.World.AddAsset(test::TestId(broken), EAssetTypeIndex::InputActionMap, { FString("no map") }, EChunkCodec::None,
		reflect::core_types::Get().InputActionMap);

	SDevice device;
	SendKey(KeyCode::W, true);
	CInputMapEvaluator input { world.LoadMap(10u) };
	const TAssetPtr<SInputActionMapData> first = input.GetMap();
	std::vector<CStreamableHandle> requests;
	// The player holds IA_Fire on the first map and is given map N, which is not loaded.
	const auto switchTo = [&] (uint32 N)
	{
		input.SetMap(first);
		SendKey(KeyCode::W, true);
		input.Evaluate(device.Tick());
		EXPECT_TRUE(input.FindActionState("IA_Fire")->bDown);
		input.SetMap(world.BeginLoadMap(N, requests.emplace_back()));
		ASSERT_TRUE(input.GetMap().IsValid() && !input.GetMap().IsReady());
		input.Evaluate(device.Tick());
		EXPECT_TRUE(input.GetActionStates().empty()) << "no actions while it loads";
	};
	const auto finishLoad = [&]
	{
		ASSERT_TRUE(test::WaitUntil([&]
		{
			world.World.Pump();
			return input.GetMap().IsReady() || input.GetMap().HasFailed();
		}));
	};

	ASSERT_NO_FATAL_FAILURE(switchTo(11u));
	ASSERT_NO_FATAL_FAILURE(finishLoad());
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), HeldDown) << "held all along";

	// The player's device goes while the map loads: every action is released, the ones that wait for their map too.
	ASSERT_NO_FATAL_FAILURE(switchTo(12u));
	input.Evaluate(nullptr);
	ASSERT_NO_FATAL_FAILURE(finishLoad());
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), JustPressed) << "the device is back with the key down: a new press";

	ASSERT_NO_FATAL_FAILURE(switchTo(13u));
	input.Evaluate(nullptr);
	SendKey(KeyCode::W, false);
	ASSERT_NO_FATAL_FAILURE(finishLoad());
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), Up) << "no second release";

	// A map that fails is no map: what waited for it is over.
	ASSERT_NO_FATAL_FAILURE(switchTo(broken));
	ASSERT_NO_FATAL_FAILURE(finishLoad());
	EXPECT_TRUE(input.GetMap().HasFailed());
	input.Evaluate(device.Tick());
	EXPECT_TRUE(input.GetActionStates().empty());
	input.SetMap(first);
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Fire")), JustPressed);
}


TEST(InputMapEvaluatorTest, AnActionsEditedKindTakesEffectWhileItsMapStays)
{
	FRT_TEST_MEMORY_POOL();
	CInputWorld world;
	world.AddAction(1u, EInputActionKind::Button);
	world.AddMap(10u, MapDocument({ MapEntry("IA_Move", 1u, { "Key W scale=0.25" }), MapEntry("IA_Turn", 1u, { "Key W scale=0.25" }, EInputActionKind::Button) }),
		{ 1u });
	CInputMapEvaluator input { world.LoadMap(10u) };
	const uint32 mapVersion = input.GetMap().GetContentVersion();
	SDevice device;
	SendKey(KeyCode::W, true);
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Move")), JustPressed);

	ASSERT_NO_FATAL_FAILURE(world.Edit(1u, ActionDocument(EInputActionKind::Axis)));
	EXPECT_EQ(input.GetMap().GetContentVersion(), mapVersion) << "only the action was reloaded";
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Move")), (SStateBits { true, false, false, std::bit_cast<uint32>(0.25f) })) << "an axis now, and still held";
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Turn")), HeldDown) << "the map's KindOverride decides";
}


TEST(InputMapEvaluatorTest, TwoEvaluatorsOfOneMapKeepTheirOwnStatesAndAMovedOneKeepsThem)
{
	FRT_TEST_MEMORY_POOL();
	CInputWorld world;
	world.AddAction(1u, EInputActionKind::Button);
	world.AddMap(10u, MapDocument({ MapEntry("IA_Fire", 1u, { "Key W", "not a binding" }) }), { 1u });
	CInputMapEvaluator first { world.LoadMap(10u) };
	CInputMapEvaluator second { first.GetMap() };
	SDevice device;
	SendKey(KeyCode::W, true);
	const CInputSystem* const system = device.Tick();
	first.Evaluate(system);
	second.Evaluate(nullptr);
	EXPECT_EQ(BitsOf(first.FindActionState("IA_Fire")), JustPressed) << "the binding that does not parse counts for nothing";
	EXPECT_EQ(BitsOf(second.FindActionState("IA_Fire")), Up);
	first.Evaluate(system);
	second.Evaluate(system);
	EXPECT_EQ(BitsOf(first.FindActionState("IA_Fire")), HeldDown);
	EXPECT_EQ(BitsOf(second.FindActionState("IA_Fire")), JustPressed);

	CInputMapEvaluator moved { std::move(first) };
	moved.Evaluate(system);
	EXPECT_EQ(BitsOf(moved.FindActionState("IA_Fire")), HeldDown);
	EXPECT_TRUE(moved.GetMap() == second.GetMap());
}


// ---------------- A map made at run time ----------------

// Random maps, each as a document and as a value made in code whose entries are in another order: the evaluator over the
// registered value gives, frame by frame, the states of the one over the loaded file, in the same order.
TEST(InputMapEvaluatorTest, AMapRegisteredAtRunTimeGivesTheStatesOfAFileWithTheSameEntries)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 MapCount = 30u;
	constexpr uint32 FrameCount = 2000u;
	constexpr uint32 FirstMap = 1000u;
	constexpr uint32 ActionAssets = 4u;
	constexpr FStringLiteral names[] = { "IA_Fire", "IA_Jump", "IA_Look", "Стрибок", "ia_fire", "IA_Use Item" };
	std::mt19937 random(20261224u);
	const auto below = [&] (uint32 Count) { return std::uniform_int_distribution<uint32>(0u, Count - 1u)(random); };

	CInputWorld world;
	CAssetManager manager(SAssetManagerDesc { .Catalog = &world.World.Catalog, .Streamable = &world.World.Get() });
	for (uint32 i = 0u; i < ActionAssets; ++i)
	{
		world.AddAction(i, i % 2u == 0u ? EInputActionKind::Button : EInputActionKind::Axis);
	}

	struct SPair
	{
		CInputMapEvaluator File;
		CInputMapEvaluator Made;
	};
	std::vector<SPair> pairs;
	uint32 reordered = 0u;
	uint32 overrides = 0u;
	for (uint32 m = 0u; m < MapCount; ++m)
	{
		SInputActionMapData made;
		std::map<FString, FString> entries;   // the document's, by name
		std::vector<SAssetId64> needs;
		const uint32 count = 1u + below(static_cast<uint32>(std::size(names)));
		while (entries.size() < count)
		{
			SInputActionEntry entry;
			entry.Name = names[below(static_cast<uint32>(std::size(names)))];
			if (entries.contains(entry.Name))
			{
				continue;
			}
			const uint32 action = below(ActionAssets);
			entry.Action.Id = test::TestId(action);
			FString text = FString::Format("  \"{}\":\n    Action: {{ $asset: {} }}\n", entry.Name, test::TestGuid(action).ToString());
			if (below(2u) == 0u)
			{
				entry.KindOverride = Pick(random, { EInputActionKind::Button, EInputActionKind::Axis });
				text.AppendFormat("    KindOverride: {}\n", enum_::ToString(*entry.KindOverride));
				++overrides;
			}
			for (uint32 b = 0u, bindings = below(5u); b < bindings; ++b)
			{
				const FString& binding = entry.Bindings.Add(FormatInputBinding(MakeRandomBinding(random)));
				text.AppendFormat("{}      - \"{}\"\n", b == 0u ? FStringView("    Bindings:\n") : FStringView(), binding);
			}
			entries.emplace(entry.Name, text);
			needs.push_back(test::TestId(action));
			made.Actions.Add(std::move(entry));
		}
		FString document("$type: frt.InputActionMap\n$version: 2\nActions:\n");
		for (const auto& [name, text] : entries)
		{
			document += text;
		}
		reordered += made.Actions[0].Name != entries.begin()->first ? 1u : 0u;

		SPair& pair = pairs.emplace_back();
		world.Add(test::TestGuid(FirstMap + m), document, needs);
		pair.File.SetMap(world.LoadMap(FirstMap + m));   // its actions are loaded with it, which the registration needs
		TAssetPtr<SInputActionMapData> registered = manager.RegisterTransient(std::move(made), SDerivedIdentity { "Test.InputMap", m });
		ASSERT_TRUE(registered.IsReady());
		ASSERT_NE(registered.GetSlot(), pair.File.GetMap().GetSlot());
		pair.Made.SetMap(std::move(registered));
	}
	EXPECT_GT(reordered, MapCount / 3u);
	EXPECT_GT(overrides, MapCount / 2u);

	SDevice device;
	SendPad(0u, true);
	uint64 compared = 0u;
	uint64 presses = 0u;
	uint64 fractions = 0u;
	for (uint32 frame = 0u; frame < FrameCount; ++frame)
	{
		SendRandomFrame(random);
		const CInputSystem* const input = device.Tick();
		for (uint32 m = 0u; m < MapCount; ++m)
		{
			SPair& pair = pairs[m];
			pair.File.Evaluate(input);
			pair.Made.Evaluate(input);
			const SInputActionMapData& entries = *pair.File.GetMap();
			const std::span<const SInputActionState> file = pair.File.GetActionStates();
			const std::span<const SInputActionState> made = pair.Made.GetActionStates();
			ASSERT_EQ(file.size(), entries.Actions.Count());
			ASSERT_EQ(made.size(), file.size()) << "map " << m;
			for (uint32 a = 0u; a < entries.Actions.Count(); ++a)
			{
				const FString& name = entries.Actions[a].Name;
				ASSERT_EQ(BitsOf(&made[a]), BitsOf(&file[a])) << "map " << m << ", frame " << frame << ", " << name.CStr();
				ASSERT_EQ(pair.Made.FindActionState(name), &made[a]) << "map " << m << ", " << name.CStr();
				++compared;
				presses += file[a].bPressed ? 1u : 0u;
				fractions += file[a].Value != 0.0f && std::abs(file[a].Value) != 1.0f ? 1u : 0u;
			}
		}
	}
	EXPECT_GT(compared, 100'000u);
	EXPECT_GT(presses, compared / 100u);
	EXPECT_GT(fractions, compared / 100u);
}


// The registered map is all that holds its action: the action stays loaded, its kind edited in its file takes effect as it
// does under a map from a file, and it goes with the map.
TEST(InputMapEvaluatorTest, AMapRegisteredAtRunTimeKeepsItsActionsLoadedAndFollowsTheirEdits)
{
	FRT_TEST_MEMORY_POOL();
	CInputWorld world;
	CAssetManager manager(SAssetManagerDesc { .Catalog = &world.World.Catalog, .Streamable = &world.World.Get() });
	world.AddAction(1u, EInputActionKind::Button);
	TAssetPtr<SInputActionData> action = world.Load<SInputActionData>(test::TestId(1u));
	const HAsset actionSlot = action.GetSlot();

	SInputActionMapData map;
	map.Actions.Add(SInputActionEntry { "IA_Turn", { test::TestId(1u) }, EInputActionKind::Button, { FString("Key W scale=0.25") } });
	map.Actions.Add(SInputActionEntry { "IA_Move", { test::TestId(1u) }, std::nullopt, { FString("Key W scale=0.25") } });
	CInputMapEvaluator input { manager.RegisterTransient(std::move(map), SDerivedIdentity { "Test.InputMap", 1u }) };
	const HAsset mapSlot = input.GetMap().GetSlot();
	action = {};
	world.World.Pump();
	EXPECT_EQ(world.World.StateOf(actionSlot), EAssetState::Ready) << "the map holds it";

	SDevice device;
	SendKey(KeyCode::W, true);
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Move")), JustPressed);
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Turn")), JustPressed);

	ASSERT_NO_FATAL_FAILURE(world.Edit(1u, ActionDocument(EInputActionKind::Axis)));
	input.Evaluate(device.Tick());
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Move")), (SStateBits { true, false, false, std::bit_cast<uint32>(0.25f) })) << "an axis now, and still held";
	EXPECT_EQ(BitsOf(input.FindActionState("IA_Turn")), HeldDown) << "the map's KindOverride decides";

	input.SetMap({});
	world.World.Pump();
	EXPECT_FALSE(world.World.Table.IsLive(mapSlot)) << "freed with its last handle";
	EXPECT_EQ(world.World.StateOf(actionSlot), EAssetState::Cached);
}
