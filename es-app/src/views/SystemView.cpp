#include "views/SystemView.h"

#include "animations/LambdaAnimation.h"
#include "guis/GuiMsgBox.h"
#include "views/UIModeController.h"
#include "views/ViewController.h"
#include "Log.h"
#include "Scripting.h"
#include "Settings.h"
#include "SystemData.h"
#include "Window.h"
#include "LocaleES.h"
#include "ApiSystem.h"
#include "SystemConf.h"
#include "guis/GuiMenu.h"
#include "AudioManager.h"
#include "Log.h"
#include "components/VideoComponent.h"
#include "components/VideoVlcComponent.h"
#include "guis/GuiNetPlay.h"
#include "SystemRandomPlaylist.h"
#include "playlists/M3uPlaylist.h"
#include "CollectionSystemManager.h"
#include "resources/TextureDataManager.h"
#include "guis/GuiTextEditPopup.h"
#include "guis/GuiTextEditPopupKeyboard.h"
#include "TextToSpeech.h"
#include "BindingManager.h"
#include "TimeOfDay.h"
#include "guis/GuiRetroAchievements.h"
#include "components/CarouselComponent.h"
#include "watchers/NetworkStateWatcher.h"
#include "streaming/MusicService.h"
#include "streaming/NowPlaying.h"
#include "streaming/AudioLevels.h"
#include "guis/GuiMusicPlayer.h"
#include "guis/GuiBatEq.h"
#include "utils/Platform.h"
#include "utils/TimeUtil.h"
#include "utils/FileSystemUtil.h"
#include <thread>

#define ROW_NOWPLAYING "nowplaying"

SystemView::SystemView(Window* window) : GuiComponent(window),
	mViewNeedsReload(true),
	mSystemInfo(window, _("SYSTEM INFO"), Font::get(FONT_SIZE_SMALL), 0x33333300, ALIGN_CENTER), mYButton("y")
{
	mExtraTransitionSpeed = 500.0f;
	mExtraTransitionHorizontal = false;

	mCamOffset = 0;
	mExtrasCamOffset = 0;
	mExtrasFadeOpacity = 0.0f;
	mExtrasFadeMove = 0.0f;
	mScreensaverActive = false;
	mDisable = false;
	mLastCursor = 0;
	mExtrasFadeOldCursor = -1;

	mSystemInfoDelay = 2000;
	mSystemInfoCountOnly = false;

	mMusicCheckTime = 0;

	mLockCamOffsetChanges = false;
	mLockExtraChanges = false;
	mPressedCursor = -1;
	mPressedPoint = Vector2i(-1, -1);

	setSize((float)Renderer::getScreenWidth(), (float)Renderer::getScreenHeight());
	populate();
	WatchersManager::RegisterNotify(this);
}

SystemView::~SystemView()
{
	WatchersManager::UnregisterNotify(this);
	mCarousel.attach(nullptr);

	for (auto sb : mStaticBackgrounds)
		delete sb;

	mStaticBackgrounds.clear();
	clearEntries();
}

void SystemView::clearEntries()
{
	for (auto& entry : mEntries)
	{
		setExtraRequired(entry, false);

		for (auto extra : entry.backgroundExtras)
			delete extra;

		entry.backgroundExtras.clear();
	}

	mEntries.clear();
	mCarousel.clear();
}

void SystemView::reloadTheme(SystemData* system)
{
	auto carousel = mCarousel.asCarousel();
	if (carousel == nullptr)
	{
		mCarousel.attach(nullptr);

		mViewNeedsReload = true;
		populate();

		goToSystem(system, false);
		return;
	}

	const std::shared_ptr<ThemeData>& theme = system->getTheme();
	getViewElements(theme);

	int idx = -1;
	for (int i = 0; i < mEntries.size(); i++)
	{
		if (mEntries[i].object == system)
		{
			idx = i;
			break;
		}
	}

	if (idx < 0)
		return;

	auto logo = carousel->getLogo(idx);
	if (logo != nullptr)
	{
		if (logo->isKindOf<TextComponent>())
			logo->applyTheme(theme, "system", "logoText", ThemeFlags::FONT_PATH | ThemeFlags::FONT_SIZE | ThemeFlags::COLOR | ThemeFlags::FORCE_UPPERCASE | ThemeFlags::LINE_SPACING | ThemeFlags::TEXT);
		else if (logo->isKindOf<ImageComponent>())
			logo->applyTheme(theme, "system", "logo", ThemeFlags::COLOR | ThemeFlags::ALIGNMENT | ThemeFlags::VISIBLE);
	}

	loadExtras(system);	
}

void SystemView::loadExtras(SystemData* system)
{
	auto it = std::find_if(mEntries.begin(), mEntries.end(), [system](const SystemViewData& ss) { return ss.object == system; });
	if (it != mEntries.cend())
	{
		// delete any existing extras
		for (auto extra : it->backgroundExtras)
			delete extra;

		it->backgroundExtras.clear();
	}

	// make background extras
	auto extras = ThemeData::makeExtras(system->getTheme(), "system", mWindow);
	for (auto extra : extras)
	{
		if (extra->isKindOf<VideoComponent>())
		{
			auto elem = system->getTheme()->getElement("system", extra->getTag(), "video");
			if (elem != nullptr && elem->has("path") && Utils::String::startsWith(elem->get<std::string>("path"), "{random"))
				((VideoComponent*)extra)->setPlaylist(std::make_shared<SystemRandomPlaylist>(system, SystemRandomPlaylist::VIDEO));
			else if (elem != nullptr && elem->has("path") && Utils::String::toLower(Utils::FileSystem::getExtension(elem->get<std::string>("path"))) == ".m3u")
				((VideoComponent*)extra)->setPlaylist(std::make_shared<M3uPlaylist>(elem->get<std::string>("path")));

			continue;
		}
		
		if (extra->isKindOf<ImageComponent>())
		{
			auto elem = system->getTheme()->getElement("system", extra->getTag(), "image");
			if (elem != nullptr && elem->has("path") && Utils::String::startsWith(elem->get<std::string>("path"), "{random"))
			{
				std::string src = elem->get<std::string>("path");

				SystemRandomPlaylist::PlaylistType type = SystemRandomPlaylist::IMAGE;

				if (src == "{random:thumbnail}")
					type = SystemRandomPlaylist::THUMBNAIL;
				else if (src == "{random:marquee}")
					type = SystemRandomPlaylist::MARQUEE;
				else if (src == "{random:fanart}")
					type = SystemRandomPlaylist::FANART;
				else if (src == "{random:titleshot}")
					type = SystemRandomPlaylist::TITLESHOT;

				((ImageComponent*)extra)->setPlaylist(std::make_shared<SystemRandomPlaylist>(system, type));
			}
		}
	}

	// sort the extras by z-index
	std::stable_sort(extras.begin(), extras.end(), [](GuiComponent* a, GuiComponent* b) { return b->getZIndex() > a->getZIndex(); });

	if (it == mEntries.cend())
	{
		SystemViewData data;
		data.object = system;
		data.backgroundExtras = extras;
		mEntries.push_back(data);
	}
	else
		it->backgroundExtras = extras;

	SystemRandomPlaylist::resetCache();
}


void SystemView::populate()
{
	// The bar's components are about to be replaced
	mRowFocus.clear();
	NowPlaying::focused = false;
	mMusicSignature.clear();

	TextureLoader::paused = true;

	clearEntries();

	for (auto system : SystemData::sSystemVector)
	{
		const std::shared_ptr<ThemeData>& theme = system->getTheme();
		if (theme == nullptr)
			continue;

		if (mViewNeedsReload)
			getViewElements(theme);

		if (system->isVisible())
		{
			mCarousel.add(system->getName(), system, true);
			loadExtras(system);

			auto carousel = mCarousel.asCarousel();
			if (carousel)
			{
				auto logo = carousel->getLogo(mCarousel.size() - 1);
				if (logo)
					ensureTexture(logo.get(), TextureLoadMode::STANDARD);
			}
		}
	}

	TextureLoader::paused = false;

	if (mEntries.size() == 0)
	{
		// Something is wrong, there is not a single system to show, check if UI mode is not full
		if (!UIModeController::getInstance()->isUIModeFull())
		{
			Settings::getInstance()->setString("UIMode", "Full");
			mWindow->pushGui(new GuiMsgBox(mWindow, "The selected UI mode has nothing to show,\n returning to UI mode: FULL", "OK", nullptr));
		}

		if (Settings::getInstance()->setString("HiddenSystems", ""))
		{
			Settings::getInstance()->saveFile();

			// refresh GUI
			populate();
			mWindow->pushGui(new GuiMsgBox(mWindow, _("ERROR: EVERY SYSTEM IS HIDDEN, RE-DISPLAYING ALL OF THEM NOW"), _("OK"), nullptr));
		}

		return;
	}

	auto grid = mCarousel.asGrid();
	if (grid)
		grid->preloadTiles();	
}

void SystemView::goToSystem(SystemData* system, bool animate)
{
	mLastCursor = -1;
	mCarousel.setCursor(system);

	if (mLastCursor == -1)
		onCursorChanged(CURSOR_STOPPED);

	if (!animate)
	{
		finishAnimation(0);
		finishAnimation(1);
		finishAnimation(2);

		mCarousel.finishAnimation(0);
	}
}

static void _moveCursorInRange(int& value, int count, int sz)
{
	if (count >= sz)
		return;

	value += count;
	if (value < 0) value += sz;
	if (value >= sz) value -= sz;
}

int SystemView::moveCursorFast(bool forward)
{
	int mCursor = mCarousel.getCursorIndex();
	int cursor = mCursor;

	if (SystemData::IsManufacturerSupported && Settings::getInstance()->getString("SortSystems") == "manufacturer" && cursor >= 0 && cursor < mEntries.size())
	{
		std::string man = mEntries[cursor].object->getSystemMetadata().manufacturer;

		int direction = forward ? 1 : -1;

		_moveCursorInRange(cursor, direction, mEntries.size());

		while (cursor != mCursor && mEntries[cursor].object->getSystemMetadata().manufacturer == man)
			_moveCursorInRange(cursor, direction, mEntries.size());

		if (!forward && cursor != mCursor)
		{
			// Find first item
			man = mEntries[cursor].object->getSystemMetadata().manufacturer;
			while (cursor != mCursor && mEntries[cursor].object->getSystemMetadata().manufacturer == man)
				_moveCursorInRange(cursor, -1, mEntries.size());

			_moveCursorInRange(cursor, 1, mEntries.size());
		}
	}
	else if (SystemData::IsManufacturerSupported && (Settings::getInstance()->getString("SortSystems") == "hardware"
			|| Settings::getInstance()->getString("SortSystems") == "hardware-year") && cursor >= 0 && cursor < mEntries.size())
	{
		std::string hwt = mEntries[mCursor].object->getSystemMetadata().hardwareType;

		int direction = forward ? 1 : -1;

		_moveCursorInRange(cursor, direction, mEntries.size());

		while (cursor != mCursor && mEntries[cursor].object->getSystemMetadata().hardwareType == hwt)
			_moveCursorInRange(cursor, direction, mEntries.size());

		if (!forward && cursor != mCursor)
		{
			// Find first item
			hwt = mEntries[cursor].object->getSystemMetadata().hardwareType;
			while (cursor != mCursor && mEntries[cursor].object->getSystemMetadata().hardwareType == hwt)
				_moveCursorInRange(cursor, -1, mEntries.size());

			_moveCursorInRange(cursor, 1, mEntries.size());
		}
	}
	else
		_moveCursorInRange(cursor, forward ? 10 : -10, mEntries.size());

	return cursor;
}

void SystemView::showQuickSearch()
{
	SystemData* all = SystemData::getSystem("all");
	if (all != nullptr)
	{
		auto updateVal = [this, all](const std::string& newVal)
		{
			auto index = all->getIndex(true);

			index->resetFilters();
			index->setTextFilter(newVal);

			ViewController::get()->reloadGameListView(all);
			ViewController::get()->goToGameList(all, false);
		};

		if (Settings::getInstance()->getBool("UseOSK"))
			mWindow->pushGui(new GuiTextEditPopupKeyboard(mWindow, _("QUICK SEARCH"), "", updateVal, false));
		else
			mWindow->pushGui(new GuiTextEditPopup(mWindow, _("QUICK SEARCH"), "", updateVal, false));
	}
}

void SystemView::showNetplay()
{
	if (!SystemData::isNetplayActivated() && SystemConf::getInstance()->getBool("global.netplay"))
		return;

	if (ApiSystem::getInstance()->getIpAddress() == "NOT CONNECTED")
		mWindow->pushGui(new GuiMsgBox(mWindow, _("YOU ARE NOT CONNECTED TO A NETWORK"), _("OK"), nullptr));
	else
		mWindow->pushGui(new GuiNetPlay(mWindow));
}

SystemData* SystemView::getSelected()
{
	return mCarousel.getSelected();
	//return dynamic_cast<SystemData*>(mCarousel.getActiveObject());
}

bool SystemView::input(InputConfig* config, Input input)
{
	if (!mRowFocus.empty() && inputRow(config, input))
		return true;

	if (mYButton.isShortPressed(config, input))
	{
		// Quick search needs the "all games" collection : when the user disabled it, fall back
		// to a random system instead of silently doing nothing.
		if (SystemData::getSystem("all") != nullptr)
			showQuickSearch();
		else
			mCarousel.setCursor(SystemData::getRandomSystem());

		return true;
	}

	// Move selection fast using group (manufacturers)
	if (mCarousel.isCarousel() || mCarousel.isTextList())
	{
		if (input.value != 0)
		{
			auto mCursor = mCarousel.getCursorIndex();

			auto carousel = mCarousel.asCarousel();
			if (carousel != nullptr && carousel->isHorizontalCarousel())
			{
				if (config->isMappedLike("left", input) || config->isMappedLike("l2", input))
				{
					mCarousel.moveSelectionBy(-1);
					return true;
				}
				if (config->isMappedLike("right", input) || config->isMappedLike("r2", input))
				{
					mCarousel.moveSelectionBy(1);
					return true;
				}
				if ((Settings::getInstance()->getBool("QuickSystemSelect") && config->isMappedLike("down", input)) || config->isMappedTo("pagedown", input))
				{
					int cursor = moveCursorFast(true);
					mCarousel.moveSelectionBy(cursor - mCursor);
					return true;
				}
				// Up reaches the row above the carousel ( now playing bar, widgets ), when the theme has one
				if (config->isMappedLike("up", input) && !getRowItems().empty())
				{
					mCarousel.stopScrolling();
					focusRow();
					return true;
				}
				if ((Settings::getInstance()->getBool("QuickSystemSelect") && config->isMappedLike("up", input)) || config->isMappedTo("pageup", input))
				{
					int cursor = moveCursorFast(false);
					mCarousel.moveSelectionBy(cursor - mCursor);
					return true;
				}
			}
			else
			{
				if (config->isMappedLike("up", input) || config->isMappedLike("l2", input))
				{
					mCarousel.moveSelectionBy(-1);
					return true;
				}
				if (config->isMappedLike("down", input) || config->isMappedLike("r2", input))
				{
					mCarousel.moveSelectionBy(1);
					return true;
				}
				if ((Settings::getInstance()->getBool("QuickSystemSelect") && config->isMappedLike("right", input)) || config->isMappedTo("pagedown", input))
				{
					int cursor = moveCursorFast(true);
					mCarousel.moveSelectionBy(cursor - mCursor);
					return true;
				}
				if ((Settings::getInstance()->getBool("QuickSystemSelect") && config->isMappedLike("left", input)) || config->isMappedTo("pageup", input))
				{
					int cursor = moveCursorFast(false);
					mCarousel.moveSelectionBy(cursor - mCursor);
					return true;
				}
			}
		}
		else
		{
			if (config->isMappedLike("left", input) ||
				config->isMappedLike("right", input) ||
				config->isMappedLike("up", input) ||
				config->isMappedLike("down", input) ||
				config->isMappedLike("pagedown", input) ||
				config->isMappedLike("pageup", input) ||
				config->isMappedLike("l2", input) ||
				config->isMappedLike("r2", input))
				mCarousel.moveSelectionBy(0);
		}
	}

	if (mCarousel.input(config, input))
		return true;

	if (input.value != 0)
	{
		bool netPlay = SystemData::isNetplayActivated() && SystemConf::getInstance()->getBool("global.netplay");
		if (netPlay && config->isMappedTo("x", input))
		{
			showNetplay();
			return true;
		}

		if (config->getDeviceId() == DEVICE_KEYBOARD && input.value && input.id == SDLK_r && SDL_GetModState() & KMOD_LCTRL && Settings::getInstance()->getBool("Debug"))
		{
			LOG(LogInfo) << " Reloading all";
			ViewController::get()->reloadAll();
			return true;
		}

#ifdef _ENABLE_FILEMANAGER_
		if (UIModeController::getInstance()->isUIModeFull()) {
			if (config->getDeviceId() == DEVICE_KEYBOARD && input.value && input.id == SDLK_F1)
			{
				ApiSystem::getInstance()->launchFileManager(mWindow);
				return true;
			}
		}
#endif

		if (config->isMappedTo(BUTTON_OK, input))
		{
			mCarousel.stopScrolling();
			ViewController::get()->goToGameList(getSelected());
			return true;
		}

		if (config->isMappedTo(BUTTON_BACK, input))
		{
			if (showNavigationBar())
				return true;
		}

		if (config->isMappedTo("x", input))
		{
			mCarousel.setCursor(SystemData::getRandomSystem());
			return true;
		}

		if (config->isMappedTo("select", input))
		{
			GuiMenu::openQuitMenu_static(mWindow, true);
			return true;
		}

	}

	return GuiComponent::input(config, input);
}

// The row above the carousel : the now playing bar ( extras named "nowplaying..." ) and the widget buttons
// ( extras named "widget<id>...", e.g. widgetpower, widgetpowerIcon : the id is the lowercase run after "widget" ).
// The theme places them : the row's order is their order on screen, left to right.
static std::string getRowItemId(const std::string& tag)
{
	std::string lower = Utils::String::toLower(tag);
	if (Utils::String::startsWith(lower, "nowplaying"))
		return ROW_NOWPLAYING;

	if (!Utils::String::startsWith(lower, "widget"))
		return "";

	std::string id;
	for (size_t i = 6; i < tag.size() && ((tag[i] >= 'a' && tag[i] <= 'z') || (tag[i] >= '0' && tag[i] <= '9')); i++)
		id += tag[i];

	return id.empty() ? "" : "widget" + id;
}

std::vector<GuiComponent*> SystemView::getRowElements(const std::string& id)
{
	std::vector<GuiComponent*> ret;

	int cursor = mCarousel.getCursorIndex();
	if (id.empty() || cursor < 0 || cursor >= mEntries.size())
		return ret;

	for (auto extra : mEntries[cursor].backgroundExtras)
		if (getRowItemId(extra->getTag()) == id)
			ret.push_back(extra);

	return ret;
}

// The items with something visible, left to right
std::vector<std::string> SystemView::getRowItems()
{
	std::vector<std::pair<float, std::string>> items;

	int cursor = mCarousel.getCursorIndex();
	if (cursor >= 0 && cursor < mEntries.size())
	{
		std::map<std::string, float> left;
		for (auto extra : mEntries[cursor].backgroundExtras)
		{
			std::string id = getRowItemId(extra->getTag());
			if (id.empty() || !extra->isVisible())
				continue;

			float x = extra->getPosition().x() - extra->getOrigin().x() * extra->getSize().x();
			auto it = left.find(id);
			if (it == left.cend() || x < it->second)
				left[id] = x;
		}

		for (auto item : left)
			items.push_back(std::make_pair(item.second, item.first));
	}

	std::sort(items.begin(), items.end());

	std::vector<std::string> ret;
	for (auto item : items)
		ret.push_back(item.second);

	return ret;
}

// The theme animates the focus with "focus" and "unfocus" storyboards on the item's elements and their children
static void playRowStoryboard(GuiComponent* comp, bool focus)
{
	if (comp->selectStoryboard(focus ? "focus" : "unfocus"))
		comp->startStoryboard();
	else if (!focus && comp->storyBoardExists("focus"))
		comp->deselectStoryboard();	// back to the properties the focus storyboard started from

	for (int i = 0; i < comp->getChildCount(); i++)
		playRowStoryboard(comp->getChild(i), focus);
}

// Forget the focus storyboards, keeping the properties they ended on
static void clearRowStoryboard(GuiComponent* comp)
{
	if (comp->isStoryBoardSelected("focus") || comp->isStoryBoardSelected("unfocus"))
		comp->deselectStoryboard(false);

	for (int i = 0; i < comp->getChildCount(); i++)
		clearRowStoryboard(comp->getChild(i));
}

// id : the row item to focus, empty to give the focus back to the carousel
void SystemView::setRowFocus(const std::string& id)
{
	if (mRowFocus == id)
		return;

	for (auto extra : getRowElements(mRowFocus))
		playRowStoryboard(extra, false);

	mRowFocus = id;
	NowPlaying::focused = (id == ROW_NOWPLAYING);

	for (auto extra : getRowElements(mRowFocus))
		playRowStoryboard(extra, true);

	updateMusicBindings(true);
	updateHelpPrompts();
}

// Up from the carousel : the now playing bar, or the first item when the theme hides the bar
bool SystemView::focusRow()
{
	auto items = getRowItems();
	if (items.empty())
		return false;

	if (std::find(items.cbegin(), items.cend(), ROW_NOWPLAYING) != items.cend())
		setRowFocus(ROW_NOWPLAYING);
	else
		setRowFocus(items[items.size() / 2]);

	return true;
}

void SystemView::moveRowFocus(int direction)
{
	auto items = getRowItems();
	auto it = std::find(items.cbegin(), items.cend(), mRowFocus);
	if (it == items.cend())
		return;

	int index = (int)(it - items.cbegin()) + direction;
	if (index >= 0 && index < items.size())
		setRowFocus(items[index]);
}

void SystemView::activateWidget(const std::string& id)
{
	if (id == "widgetpower")
		GuiMenu::openQuitMenu_static(mWindow);
	else if (id == "widgetart" || id == "widgetalbumart")
		GuiAlbumArt::show(mWindow);

	else if (id == "widgetfreeview")
		switchToFreeview();

	else if (id == "widgeteq")
		GuiBatEq::show(mWindow);

	else if (id == "widgetbatohot")
		launchBatohot();
}

// The controller button : Batohot's settings app, a game in Ports. The first Ports game whose name or file
// has "batohot" in it, or the file set in espro.batohot.game
void SystemView::launchBatohot()
{
	auto ports = SystemData::getSystem("ports");
	if (ports == nullptr)
	{
		mWindow->displayNotificationMessage(_("BATOHOT WAS NOT FOUND IN PORTS"));
		return;
	}

	std::string wanted = Settings::getInstance()->getString("espro.batohot.game");

	FileData* found = nullptr;
	for (auto game : ports->getRootFolder()->getFilesRecursive(GAME))
	{
		if (!wanted.empty())
		{
			if (game->getPath() == wanted)
			{
				found = game;
				break;
			}
			continue;
		}

		std::string name = Utils::String::toLower(game->getName());
		std::string file = Utils::String::toLower(Utils::FileSystem::getFileName(game->getPath()));
		if (name.find("batohot") != std::string::npos || file.find("batohot") != std::string::npos)
		{
			found = game;
			break;
		}
	}

	if (found == nullptr)
	{
		mWindow->displayNotificationMessage(_("BATOHOT WAS NOT FOUND IN PORTS"));
		return;
	}

	setRowFocus("");
	ViewController::get()->launch(found);
}

// The Freeview button : the TV switches to Freeview, over the network (Android TV) or HDMI-CEC. ESPro's espro-freeview script
// does it (setting espro.freeview.command to use another one), on its own thread : CEC takes a moment
void SystemView::switchToFreeview()
{
	std::string command = Settings::getInstance()->getString("espro.freeview.command");
	if (command.empty())
	{
		for (auto path : { "/userdata/system/espro-combined/espro/espro-freeview", "/userdata/system/espro/espro-freeview" })
		{
			if (Utils::FileSystem::exists(path))
			{
				command = std::string("bash ") + path;
				break;
			}
		}
	}

	if (command.empty())
	{
		mWindow->displayNotificationMessage(_("THE FREEVIEW SCRIPT IS NOT INSTALLED"));
		return;
	}

	Window* window = mWindow;
	std::thread([window, command]
	{
		Utils::Platform::ProcessStartInfo process(command);
		process.waitForExit = true;
#ifndef WIN32
		process.stdoutFilename = "espro-freeview-es.log";
		process.stderrFilename = "espro-freeview-es.log";
#endif
		int code = process.run();

		if (code == 0)
			return;

		window->postToUiThread([window, code]
		{
			if (code == 2)
				window->displayNotificationMessage(_("FREEVIEW IS NOT SET UP : NO TV ADDRESS AND NO HDMI-CEC ADAPTER"));
			else if (code == 3)
				window->displayNotificationMessage(_("ACCEPT THE NETWORK DEBUGGING PROMPT ON THE TV, THEN TRY AGAIN"));
			else
				window->displayNotificationMessage(_("THE TV DID NOT ANSWER"));
		});
	}).detach();
}

bool SystemView::inputRow(InputConfig* config, Input input)
{
	// The quit menu stays one press away
	if (config->isMappedTo("select", input))
		return false;

	// Releases too : they mustn't reach the carousel
	if (input.value == 0)
		return true;

	if (config->isMappedLike("down", input) || config->isMappedTo(BUTTON_BACK, input))
		setRowFocus("");
	else if (config->isMappedLike("left", input))
		moveRowFocus(-1);
	else if (config->isMappedLike("right", input))
		moveRowFocus(1);
	else if (mRowFocus == ROW_NOWPLAYING)
	{
		// Batocera names the face buttons by position (SNES) : on an Xbox pad "y" is the X button and "x" the Y one. Either plays or pauses
		if (config->isMappedTo("y", input) || config->isMappedTo("x", input))
			NowPlaying::togglePause();
		else if (config->isMappedTo(BUTTON_OK, input))
			openMusicScreen();
	}
	else if (config->isMappedTo(BUTTON_OK, input))
	{
		std::string id = mRowFocus;
		// The screens it opens return to the carousel, as the music screen does
		if (id == "widgetpower" || id == "widgetart" || id == "widgetalbumart" || id == "widgeteq")
			setRowFocus("");

		activateWidget(id);
	}

	return true;
}

// Leaving the screen goes back to the carousel, not to the bar
void SystemView::openMusicScreen()
{
	setRowFocus("");
	GuiMusicPlayer::show(mWindow, NowPlaying::getMusicScreenService());
}

// The equaliser's bars (extras widgeteqBar1..9) follow the loudness of the music's frequency bands instead of
// their own loop. They keep their bottom edge : their height grows by up to 3.8 % of the screen. If the audio
// can't be captured, or no music plays, the theme's own animation (or flat bars) shows as before.
void SystemView::updateEqualiser()
{
	if (!Settings::getInstance()->getBool("espro.eq.reactive") || !NowPlaying::barShown)
		return;

	int cursor = mCarousel.getCursorIndex();
	if (cursor < 0 || cursor >= mEntries.size())
		return;

	std::vector<std::pair<GuiComponent*, int>> bars;
	for (auto extra : mEntries[cursor].backgroundExtras)
	{
		const std::string& tag = extra->getTag();
		if (tag.size() == 13 && tag.compare(0, 12, "widgeteqBar") == 0 && tag[12] >= '1' && tag[12] <= '9')
			bars.push_back(std::make_pair(extra, tag[12] - '1'));
	}

	if (bars.empty() || !NowPlaying::get().playing)
		return;

	AudioLevels::request();
	if (!AudioLevels::isLive())
		return;

	float screenH = (float)Renderer::getScreenHeight();
	for (auto& bar : bars)
	{
		auto extra = bar.first;
		// The rest height and bottom edge are those of the flat copy, which the theme doesn't animate
		auto it = mEqBase.find(extra);
		if (it == mEqBase.end())
		{
			auto pos = extra->getPosition();
			auto size = extra->getSize();
			float restH = size.y();
			for (auto flat : mEntries[cursor].backgroundExtras)
				if (flat->getTag() == extra->getTag() + "Flat")
					restH = flat->getSize().y(), pos = flat->getPosition();
			it = mEqBase.insert(std::make_pair(extra, Vector3f(pos.y(), restH, 0))).first;
		}

		float restY = it->second.x(), restH = it->second.y();
		float h = restH + AudioLevels::get(bar.second) * 0.038f * screenH;
		auto size = extra->getSize();
		auto pos = extra->getPosition();
		extra->setSize(size.x(), h);
		extra->setPosition(pos.x(), restY + restH - h);
	}
}

// Only the components showing {music:...} : the rest of the extras don't change with the music
void SystemView::updateMusicBindings(bool force)
{
	int cursor = mCarousel.getCursorIndex();
	if (cursor < 0 || cursor >= mEntries.size())
		return;

	std::vector<GuiComponent*> musicExtras;
	for (auto extra : mEntries[cursor].backgroundExtras)
		if (BindingManager::hasMusicBindings(extra))
			musicExtras.push_back(extra);

	if (musicExtras.empty())
		return;

	// the clock's {global:time} changes once a minute
	std::string signature = NowPlaying::get().signature() + "|" + Utils::Time::timeToString(time(0), "%H:%M %d");
	if (!force && signature == mMusicSignature)
		return;

	mMusicSignature = signature;

	auto system = getSelected();
	for (auto extra : musicExtras)
		BindingManager::updateBindings(extra, system);
}

// The time-of-day scene changes with the clock, or when its settings change : refresh the extras that use it
void SystemView::updateTimeBindings(bool force)
{
	std::string scene = TimeOfDay::current();
	if (!force && scene == mTimeScene)
		return;

	mTimeScene = scene;

	int cursor = mCarousel.getCursorIndex();
	if (cursor < 0 || cursor >= mEntries.size())
		return;

	auto system = getSelected();
	if (system == nullptr)
		return;

	for (auto extra : mEntries[cursor].backgroundExtras)
		if (BindingManager::hasTimeBindings(extra))
			BindingManager::updateBindings(extra, system);
}

bool SystemView::showNavigationBar()
{
	if (!SystemData::IsManufacturerSupported)
		return false;

	auto grid = mCarousel.asGrid();
	if (grid && !grid->getGroupBy().empty())
		return false;

	auto sortMode = Settings::getInstance()->getString("SortSystems");
	if (sortMode == "alpha")
	{
		showNavigationBar(_("GO TO LETTER"), [](SystemData* meta) { if (meta->isCollection()) return _("COLLECTIONS"); return Utils::String::toUpper(meta->getSystemMetadata().fullName.substr(0, 1)); });
		return true;
	}
	else if (sortMode == "manufacturer" || sortMode == "subgroup")
	{
		showNavigationBar(_("GO TO MANUFACTURER"), [](SystemData* meta) { return meta->getSystemMetadata().manufacturer; });
		return true;
	}
	else if (sortMode == "hardware" || sortMode == "hardware-year")
	{
		showNavigationBar(_("GO TO HARDWARE"), [](SystemData* meta) { return meta->getSystemMetadata().hardwareType; });
		return true;
	}
	else if (sortMode == "releaseDate")
	{
		showNavigationBar(_("GO TO DECADE"), [](SystemData* meta) { if (meta->getSystemMetadata().releaseYear == 0) return _("Unknown"); return std::to_string((meta->getSystemMetadata().releaseYear / 10) * 10) + "'s"; });
		return true;
	}

	return false;
}

void SystemView::showNavigationBar(const std::string& title, const std::function<std::string(SystemData* system)>& selector)
{
	mCarousel.stopScrolling();

	int mCursor = mCarousel.getCursorIndex();

	GuiSettings* gs = new GuiSettings(mWindow, title, "-----", nullptr, false, false);

	int idx = 0;
	std::string sel = selector(getSelected());

	std::string man = "*-*";
	for (int i = 0; i < SystemData::sSystemVector.size(); i++)
	{
		auto system = SystemData::sSystemVector[i];
		if (!system->isVisible())
			continue;

		auto mf = selector(system);
		if (man != mf)
		{
			std::vector<std::string> names;
			for (auto sy : SystemData::sSystemVector)
				if (sy->isVisible() && selector(sy) == mf)
					names.push_back(sy->getFullName());

			gs->getMenu().addWithDescription(mf, Utils::String::join(names, ", "), nullptr, [this, mCursor, gs, system, idx]
				{
					mCarousel.moveSelectionBy(idx - mCursor);
					mCarousel.moveSelectionBy(0);

					auto pthis = this;

					delete gs;

					pthis->mLastCursor = -1;
					pthis->onCursorChanged(CURSOR_STOPPED);

				}, "", sel == mf);

			man = mf;
		}

		idx++;
	}

	float w = Math::min(Renderer::getScreenWidth() * 0.5, ThemeData::getMenuTheme()->Text.font->sizeText("S").x() * 31.0f);
	w = Math::max(w, Renderer::getScreenWidth() / 3.0f);

	// a panel on the left of the screen, with the same air around it as the home screen's glass
	// ( the menu's background art reaches beyond the menu itself : about 0.044 of the screen height )
	const float margin = Renderer::getScreenHeight() * 0.0625f;
	gs->setPositionLocked(true);
	gs->getMenu().setSize(w, Renderer::getScreenHeight() - margin * 2.0f);

	gs->getMenu().animateTo(
		Vector2f(-w, margin),
		Vector2f(margin, margin), AnimateFlags::OPACITY | AnimateFlags::POSITION);

	mWindow->pushGui(gs);
}

void SystemView::OnWatcherChanged(IWatcher* component)
{
	if (dynamic_cast<NetworkStateWatcher*>(component) != nullptr)
		mNetworkBindingsDirty = true;
}

void SystemView::update(int deltaTime)
{
	// Watcher notifications arrive on a worker thread; refresh the theme here.
	if (mNetworkBindingsDirty.exchange(false))
		updateExtraTextBinding();

	mTimeCheckTime += deltaTime;
	if (mTimeCheckTime >= 1000)
	{
		mTimeCheckTime = 0;
		updateTimeBindings();
	}

	// The music services poll their daemon on their own thread : only read what they got
	mMusicCheckTime += deltaTime;
	if (mMusicCheckTime >= 250)
	{
		mMusicCheckTime = 0;
		updateMusicBindings();

		auto items = getRowItems();
		bool hasBar = std::find(items.cbegin(), items.cend(), ROW_NOWPLAYING) != items.cend();
		if (hasBar)
			NowPlaying::barInTheme = true;

		NowPlaying::barShown = hasBar && isShowing() && !mDisable && !mScreensaverActive;

		// e.g. the theme hides the bar when the music stops
		if (!mRowFocus.empty() && std::find(items.cbegin(), items.cend(), mRowFocus) == items.cend())
			setRowFocus("");
	}

	mCarousel.update(deltaTime);
	mSystemInfo.update(deltaTime);

	for (auto sb : mStaticBackgrounds)
		sb->update(deltaTime);

	for (auto& entry : mEntries)
		for (auto extra : entry.backgroundExtras)
			extra->update(deltaTime);

	updateEqualiser();

	GuiComponent::update(deltaTime);

	// Long press on the west button always selects a random system, matching the game list view.
	// It used to do so only when netplay was enabled, and otherwise just repeated the quick
	// search already bound to the short press.
	if (mYButton.isLongPressed(deltaTime))
		mCarousel.setCursor(SystemData::getRandomSystem());
}

void SystemView::updateExtraTextBinding()
{
	int mCursor = mCarousel.getCursorIndex();
	if (mCursor < 0 || mCursor >= mEntries.size())
		return;

	auto system = getSelected();
	if (system == nullptr)
		return;

	for (auto extra : mEntries[mCursor].backgroundExtras)
		BindingManager::updateBindings(extra, system);

	mMusicSignature = NowPlaying::get().signature() + "|" + Utils::Time::timeToString(time(0), "%H:%M %d");
}

void SystemView::onCursorChanged(const CursorState& state)
{
	if (mCarousel.size() == 0)
		return;

	int mCursor = mCarousel.getCursorIndex();

	if (AudioManager::isInitialized())
		AudioManager::getInstance()->changePlaylist(getSelected()->getTheme());

	Utils::FileSystem::preloadFileSystemCache(mEntries.at(mCursor).object->getRootFolder()->getPath(), true);

	// update help style
	updateHelpPrompts();

	float startPos = mCamOffset;

	float posMax = (float)mEntries.size();
	float target = (float)mCursor;

	// what's the shortest way to get to our target?
	// it's one of these...

	float endPos = target; // directly
	float dist = abs(endPos - startPos);

	if (abs(target + posMax - startPos) < dist)
		endPos = target + posMax; // loop around the end (0 -> max)
	if (abs(target - posMax - startPos) < dist)
		endPos = target - posMax; // loop around the start (max - 1 -> -1)

	// animate mSystemInfo's opacity (fade out, wait, fade back in)
	cancelAnimation(1);
	cancelAnimation(2);

	std::string defaultTransition = mExtraTransitionType;
	float transitionSpeed = mExtraTransitionSpeed;

	std::string transition_style = Settings::TransitionStyle();
	if (transition_style == "auto")
	{
		if (defaultTransition == "instant" || defaultTransition == "fade" || defaultTransition == "slide" || defaultTransition == "fade & slide")
			transition_style = defaultTransition;
		else
			transition_style = "slide";
	}

	bool goFast = transition_style == "instant" || mSystemInfoDelay == 0;
	const float infoStartOpacity = mSystemInfo.getOpacity() / 255.f;

	Animation* infoFadeOut = new LambdaAnimation(
		[infoStartOpacity, this](float t)
		{
			mSystemInfo.setOpacity((unsigned char)(Math::lerp(infoStartOpacity, 0.f, t) * 255));
		}, (int)(infoStartOpacity * (goFast ? 10 : 150)));

	unsigned int gameCount = getSelected()->getGameCountInfo()->visibleGames;

	updateExtraTextBinding();

	// also change the text after we've fully faded out
	if (!mLockExtraChanges)
	{
		setAnimation(infoFadeOut, 0, [this, gameCount]
			{
				if (!getSelected()->isGameSystem() && !getSelected()->isGroupSystem())
					mSystemInfo.setText(_("CONFIGURATION"));
				else if (mSystemInfoCountOnly)
					mSystemInfo.setText(std::to_string(gameCount));
				else
				{
					std::stringstream ss;
					char strbuf[256];

					if (getSelected() == CollectionSystemManager::get()->getCustomCollectionsBundle())
					{
						int collectionCount = getSelected()->getRootFolder()->getChildren().size();
						snprintf(strbuf, 256, ngettext("%i COLLECTION", "%i COLLECTIONS", collectionCount), collectionCount);
					}
					else if (getSelected()->hasPlatformId(PlatformIds::PLATFORM_IGNORE) && !getSelected()->isCollection())
						snprintf(strbuf, 256, ngettext("%i ITEM", "%i ITEMS", gameCount), gameCount);
					else
						snprintf(strbuf, 256, ngettext("%i GAME", "%i GAMES", gameCount), gameCount);

					ss << strbuf;
					mSystemInfo.setText(ss.str());
				}

				mSystemInfo.onShow();
			}, false, 1);
	}

	if (!mSystemInfo.hasStoryBoard())
	{
		Animation* infoFadeIn = new LambdaAnimation(
			[this](float t)
			{
				mSystemInfo.setOpacity((unsigned char)(Math::lerp(0.f, 1.f, t) * 255));
			}, goFast ? 10 : 300);

		// wait 600ms to fade in
		setAnimation(infoFadeIn, goFast ? 0 : mSystemInfoDelay, nullptr, false, 2);
	}

	// no need to animate transition, we're not going anywhere (probably mEntries.size() == 1)
	if (endPos == mCamOffset && endPos == mExtrasCamOffset)
		return;

	// tts
	if (state == CURSOR_STOPPED)
	{
		TextToSpeech::getInstance()->say(getSelected()->getFullName());
		Scripting::fireEvent("system-selected", getSelected()->getName());
	}

	if (mLastCursor == mCursor)
		return;

	int oldCursor = mLastCursor;
	mLastCursor = mCursor;

	Animation* anim;
	bool move_carousel = Settings::getInstance()->getBool("MoveCarousel");
	if (Settings::PowerSaverMode() == "instant")
		move_carousel = false;

	bool lockExtraChanges = mLockExtraChanges;

	if (transition_style == "fade" || transition_style == "fade & slide")
	{
		anim = new LambdaAnimation([this, lockExtraChanges, startPos, endPos, posMax, move_carousel, oldCursor, transition_style](float t)
			{
				mExtrasFadeOldCursor = oldCursor;

				float f = Math::lerp(startPos, endPos, Math::easeOutQuint(t));

				if (f < 0) f += posMax;
				if (f >= posMax) f -= posMax;

				if (!mLockCamOffsetChanges)
					this->mCamOffset = move_carousel ? f : endPos;

				if (!lockExtraChanges)
				{
					this->mExtrasFadeOpacity = Math::lerp(1, 0, Math::easeOutQuint(t));

					if (transition_style == "fade & slide")
						this->mExtrasFadeMove = Math::lerp(1, 0, Math::easeOutCubic(t));

					this->mExtrasCamOffset = endPos;
				}

			}, transitionSpeed);
	}
	else if (transition_style == "slide")
	{
		anim = new LambdaAnimation([this, lockExtraChanges, startPos, endPos, posMax, move_carousel](float t)
			{
				float f = Math::lerp(startPos, endPos, Math::easeOutQuint(t));
				if (f < 0) f += posMax;
				if (f >= posMax) f -= posMax;

				if (!mLockCamOffsetChanges)
					this->mCamOffset = move_carousel ? f : endPos;

				if (!lockExtraChanges)
					this->mExtrasCamOffset = f;

			}, transitionSpeed);
	}
	else // instant
	{
		anim = new LambdaAnimation([this, lockExtraChanges, startPos, endPos, posMax, move_carousel](float t)
			{
				float f = Math::lerp(startPos, endPos, Math::easeOutQuint(t));
				if (f < 0) f += posMax;
				if (f >= posMax) f -= posMax;

				if (!mLockCamOffsetChanges)
					this->mCamOffset = move_carousel ? f : endPos;

				if (!lockExtraChanges)
					this->mExtrasCamOffset = endPos;

			}, move_carousel ? transitionSpeed : 1);
	}

	if (!mLockExtraChanges)
	{
		for (int i = 0; i < mEntries.size(); i++)
			if (i != oldCursor && i != mCursor)
				activateExtras(i, false);

		activateExtras(mCursor);
	}

	setAnimation(anim, 0, [this, mCursor, lockExtraChanges]
		{
			if (!lockExtraChanges)
			{
				mExtrasFadeOpacity = 0.0f;
				mExtrasFadeMove = 0.0f;
				mExtrasFadeOldCursor = -1;

				int currentCursor = mCarousel.getCursorIndex();

				for (int i = 0; i < mEntries.size(); i++)
					if (i != currentCursor)
						activateExtras(i, false);
			}
		}, false, 0);
}

void SystemView::render(const Transform4x4f& parentTrans)
{
	if (mEntries.size() == 0 || !mVisible)
		return;  // nothing to render

	Transform4x4f trans = getTransform() * parentTrans;

	auto rect = Renderer::getScreenRect(trans, mSize);
	if (!Renderer::isVisibleOnScreen(rect))
		return;

	auto carouselZindex = mCarousel.getZIndex();
	auto systemInfoZIndex = mSystemInfo.getZIndex();
	auto minMax = std::minmax(carouselZindex, systemInfoZIndex);
	
	renderExtras(trans, INT16_MIN, minMax.first);

	for (auto sb : mStaticBackgrounds)
		sb->render(trans);

	if (mCarousel.getZIndex() > mSystemInfo.getZIndex())
		renderInfoBar(trans);	
	else
		renderCarousel(trans);

	renderExtras(trans, minMax.first, minMax.second);

	if (mCarousel.getZIndex() > mSystemInfo.getZIndex())
		renderCarousel(trans);	
	else
		renderInfoBar(trans);

	renderExtras(trans, minMax.second, INT16_MAX);
}

std::vector<HelpPrompt> SystemView::getHelpPrompts()
{
	if (!mRowFocus.empty() && mRowFocus != ROW_NOWPLAYING)
	{
		std::vector<HelpPrompt> prompts;
		prompts.push_back(HelpPrompt("left/right", _("CHOOSE")));
		if (mRowFocus == "widgetpower")
			prompts.push_back(HelpPrompt(BUTTON_OK, _("QUIT"), [&] { setRowFocus(""); GuiMenu::openQuitMenu_static(mWindow); }));
		else if (mRowFocus == "widgetbatohot")
			prompts.push_back(HelpPrompt(BUTTON_OK, _("CONTROLLERS"), [&] { launchBatohot(); }));
		else if (mRowFocus == "widgetfreeview")
			prompts.push_back(HelpPrompt(BUTTON_OK, "FREEVIEW", [&] { switchToFreeview(); }));
		else if (mRowFocus == "widgetart" || mRowFocus == "widgetalbumart")
			prompts.push_back(HelpPrompt(BUTTON_OK, _("OPEN"), [&] { setRowFocus(""); GuiAlbumArt::show(mWindow); }));
		else if (mRowFocus == "widgeteq")
			prompts.push_back(HelpPrompt(BUTTON_OK, _("EQUALISER"), [&] { setRowFocus(""); GuiBatEq::show(mWindow); }));
		prompts.push_back(HelpPrompt(BUTTON_BACK, _("BACK"), [&] { setRowFocus(""); }));
		return prompts;
	}

	if (mRowFocus == ROW_NOWPLAYING)
	{
		auto service = NowPlaying::getMusicScreenService();

		std::vector<HelpPrompt> prompts;
		prompts.push_back(HelpPrompt("left/right", _("CHOOSE")));
		prompts.push_back(HelpPrompt("y", _("PLAY") + std::string("/") + _("PAUSE"), [&] { NowPlaying::togglePause(); }));
		prompts.push_back(HelpPrompt(BUTTON_OK, service != nullptr ? Utils::String::toUpper(service->getName()) : _("MUSIC"), [&] { openMusicScreen(); }));
		prompts.push_back(HelpPrompt(BUTTON_BACK, _("BACK"), [&] { setRowFocus(""); }));
		return prompts;
	}

	std::vector<HelpPrompt> prompts = mCarousel.getHelpPrompts();

	auto selected = getSelected();
	prompts.push_back(HelpPrompt(BUTTON_OK, selected != nullptr && selected->isKodiLauncher() ? _("OPEN KODI") : _("SELECT"), [&] {ViewController::get()->goToGameList(getSelected()); }));

	bool netPlay = SystemData::isNetplayActivated() && SystemConf::getInstance()->getBool("global.netplay");

	if (netPlay)
	{
		prompts.push_back(HelpPrompt("x", _("NETPLAY"), [&] { showNetplay(); }));
		prompts.push_back(HelpPrompt("y", _("SEARCH") + std::string("/") + _("RANDOM"), [&] { showQuickSearch(); })); // QUICK 
	}
	else
	{
		prompts.push_back(HelpPrompt("x", _("RANDOM")));
		if (SystemData::getSystem("all") != nullptr)
			prompts.push_back(HelpPrompt("y", _("SEARCH") + std::string("/") + _("RANDOM"), [&] { showQuickSearch(); })); // QUICK 
		else
			prompts.push_back(HelpPrompt("y", _("RANDOM"), [&] { mCarousel.setCursor(SystemData::getRandomSystem()); }));
	}

	if (SystemData::IsManufacturerSupported && !mCarousel.hasGroups())
		prompts.push_back(HelpPrompt("b", _("NAVIGATION BAR"), [&] { showNavigationBar(); }));

#ifdef _ENABLE_FILEMANAGER_
	if (UIModeController::getInstance()->isUIModeFull()) {
		prompts.push_back(HelpPrompt("F1", _("FILES")));
	}
#endif

	return prompts;
}

HelpStyle SystemView::getHelpStyle()
{
	int mCursor = mCarousel.getCursorIndex();

	HelpStyle style;
	
	if (mEntries.size())
		style.applyTheme(mEntries.at(mCursor).object->getTheme(), "system");

	return style;
}

void  SystemView::onThemeChanged(const std::shared_ptr<ThemeData>& theme)
{
	LOG(LogDebug) << "SystemView::onThemeChanged()";

	mViewNeedsReload = true;
	populate();
}

//  Get the ThemeElements that make up the SystemView.
void  SystemView::getViewElements(const std::shared_ptr<ThemeData>& theme)
{
	LOG(LogDebug) << "SystemView::getViewElements()";

	const ThemeData::ThemeElement* textListElem = theme->getElement("system", "textlist", "textlist");
	if (textListElem)
	{
		if (!mCarousel.isTextList())
		{
			auto textListNative = new TextListComponent<SystemData*>(mWindow);
			textListNative->setCursorChangedCallback([this](CursorState state) { onCursorChanged(state); });
			mCarousel.attach(textListNative);
		}
		
		getDefaultElements();
		mCarousel.applyTheme(theme, "system", "textlist", ThemeFlags::ALL);
	}
	else
	{
		const ThemeData::ThemeElement* imageGridElem = theme->getElement("system", "imagegrid", "imagegrid");
		if (imageGridElem)
		{
			if (!mCarousel.isGrid())
			{
				auto imageGridNative = new ImageGridComponent<SystemData*>(mWindow);
				imageGridNative->setThemeName("system");
				imageGridNative->setCursorChangedCallback([this](CursorState state) { onCursorChanged(state); });
				mCarousel.attach(imageGridNative);				
			}

			getDefaultElements();

			mCarousel.applyTheme(theme, "system", "imagegrid", ThemeFlags::ALL);
		}
		else
		{
			if (!mCarousel.isCarousel())
			{
				auto carouselNative = new CarouselComponent(mWindow);
				carouselNative->setDefaultBackground(0xFFFFFFD8, 0xFFFFFFD8, true);
				carouselNative->setThemedContext("logo", "logoText", "systemcarousel", "carousel", CarouselType::HORIZONTAL, CarouselImageSource::IMAGE);
				carouselNative->setCursorChangedCallback([this](CursorState state) { onCursorChanged(state); });
				
				mCarousel.attach(carouselNative);
			}
						
			getDefaultElements();

			mCarousel.applyTheme(theme, "system", "systemcarousel", ThemeFlags::ALL);

			const ThemeData::ThemeElement* carouselElem = theme->getElement("system", "systemcarousel", "carousel");
			if (carouselElem)
				getCarouselFromTheme(carouselElem);
		}
	}

	// load <system name="system" extraTransition="" extraTransitionSpeed="" extraTransitionHorizontal=""> attributes overrides
	auto carousel = mCarousel.asCarousel();
	mExtraTransitionType = carousel ? carousel->getDefaultTransition() : "fade";
	mExtraTransitionSpeed = carousel ? carousel->getTransitionSpeed() : 350.0f;
	mExtraTransitionHorizontal = carousel ? carousel->isHorizontalCarousel() : false;
	
	auto view = theme->getView("system");
	if (view != nullptr)
	{
		if (!view->extraTransition.empty())
			mExtraTransitionType = view->extraTransition;

		if (view->extraTransitionSpeed >= 0.0f)
			mExtraTransitionSpeed = view->extraTransitionSpeed;

		if (!view->extraTransitionDirection.empty())
			mExtraTransitionHorizontal = view->extraTransitionDirection != "vertical";
	}

	const ThemeData::ThemeElement* sysInfoElem = theme->getElement("system", "systemInfo", "text");
	if (sysInfoElem)
	{
		mSystemInfo.applyTheme(theme, "system", "systemInfo", ThemeFlags::ALL);
		mSystemInfo.setOpacity(0);
	}

	for (auto sb : mStaticBackgrounds) delete sb;
	mStaticBackgrounds.clear();

	for (auto name : theme->getElementNames("system", "image"))
	{
		if (Utils::String::startsWith(name, "staticBackground"))
		{
			ImageComponent* staticBackground = new ImageComponent(mWindow, false);
			staticBackground->applyTheme(theme, "system", name, ThemeFlags::ALL);
			mStaticBackgrounds.push_back(staticBackground);
		}
	}

	for (auto name : theme->getElementNames("system", "video"))
	{
		if (Utils::String::startsWith(name, "staticBackground"))
		{
			VideoVlcComponent* sv = new VideoVlcComponent(mWindow);
			sv->applyTheme(theme, "system", name, ThemeFlags::ALL);
			mStaticBackgrounds.push_back(sv);
		}
	}

	std::stable_sort(mStaticBackgrounds.begin(), mStaticBackgrounds.end(), [](GuiComponent* a, GuiComponent* b) { return b->getZIndex() > a->getZIndex(); });

	mViewNeedsReload = false;
}

//  Render system carousel
void SystemView::renderCarousel(const Transform4x4f& trans)
{	
	mCarousel.render(trans);
}

void SystemView::renderInfoBar(const Transform4x4f& trans)
{
	Renderer::setMatrix(trans);
	mSystemInfo.render(trans);
}

void SystemView::setExtraRequired(SystemViewData& data, bool required)
{
	auto setTexture = [](GuiComponent* extra, const std::function<void(std::shared_ptr<TextureResource>)>& func)
	{
		if (extra->isKindOf<ImageComponent>())
		{
			auto tex = ((ImageComponent*)extra)->getTexture();
			if (tex != nullptr)
				func(tex);
		}
	};

	// Disable unloading for textures that will have to display 
	for (GuiComponent* extra : data.backgroundExtras)
		setTexture(extra, [required](std::shared_ptr<TextureResource> x) { x->setRequired(required); });
}

void SystemView::ensureTexture(GuiComponent* extra, TextureLoadMode mode)
{
	if (extra == nullptr)
		return;

	ImageComponent* image = dynamic_cast<ImageComponent*>(extra);
	if (image != nullptr)
	{
		auto tex = image->getTexture();
		if (tex == nullptr || tex->isLoaded())
			return;

		tex->reload(mode);
	}

	for (auto child : extra->enumerateExtraChildrens())
	{
		image = dynamic_cast<ImageComponent*>(child);
		if (image != nullptr)
		{
			auto tex = image->getTexture();
			if (tex == nullptr)
				return;

			tex->reload(mode);
		}
	}
}

void SystemView::preloadExtraNeighbours(int cursor)
{
	// Make sure near textures are in at top position & will be released last if VRAM is required
	int distances[] = { -2, 2, -1, 1, 0 };

	for (int dx = 0; dx < 5; dx++)
	{
		int i = cursor + distances[dx];
		int index = i % (int)mEntries.size();
		if (index < 0)
			index += (int)mEntries.size();

		TextureLoadMode loadMode = abs(distances[dx]) <= 1 ? TextureLoadMode::STANDARD : TextureLoadMode::LOADNOMOVETOTOP;

		auto carousel = mCarousel.asCarousel();
		if (carousel)
		{
			auto logo = carousel->getLogo(index);
			if (logo)
				ensureTexture(logo.get(), loadMode);
		}

		SystemViewData& entry = mEntries.at(index);
		for (auto extra : entry.backgroundExtras)
			ensureTexture(extra, loadMode);
	}
}

// Draw background extras
void SystemView::renderExtras(const Transform4x4f& trans, float lower, float upper)
{
	int mCursor = mCarousel.getCursorIndex();

	int min = (int)mExtrasCamOffset;
	int max = (int)(mExtrasCamOffset + 0.99999f);

	int extrasCenter = (int)mExtrasCamOffset;

	Renderer::pushClipRect(Vector2i::Zero(), Vector2i((int)mSize.x(), (int)mSize.y()));

	std::unordered_set<std::string> allPaths;
	std::unordered_set<std::string> paths;
	std::unordered_set<std::string> allValues;
	std::unordered_set<std::string> values;

	if (mExtrasFadeOpacity && mExtrasFadeOldCursor >= 0 && mExtrasFadeOldCursor < mEntries.size() && mExtrasFadeOldCursor != mCursor)
	{
		// ExtrasFadeOpacity : Collect images paths & text values		
		// paths & values must have only the elements that are not common 
		if (mCursor >= 0 && mCursor < mEntries.size())
		{
			for (GuiComponent* extra : mEntries.at(mCursor).backgroundExtras)
			{
				if (extra->getZIndex() < lower || extra->getZIndex() >= upper)
					continue;

				if (extra->isStaticExtra())
					continue;

				std::string value = extra->getValue();
				if (extra->isKindOf<VideoComponent>())
					paths.insert(value);
				else if (extra->isKindOf<ImageComponent>())
					paths.insert(value);
				else if (extra->isKindOf<TextComponent>())
					values.insert(value);
			}

			allValues = values;
			allPaths = paths;

			for (GuiComponent* extra : mEntries.at(mExtrasFadeOldCursor).backgroundExtras)
			{
				if (extra->getZIndex() < lower || extra->getZIndex() >= upper)
					continue;

				if (extra->isStaticExtra())
					continue;

				std::string value = extra->getValue();
				if (extra->isKindOf<VideoComponent>())
					paths.erase(value);
				else if (extra->isKindOf<ImageComponent>())
					paths.erase(value);
				else if (extra->isKindOf<TextComponent>())
					values.erase(value);
			}
		}

		Renderer::pushClipRect(Vector2i((int)trans.translation()[0], (int)trans.translation()[1]), Vector2i((int)mSize.x(), (int)mSize.y()));

		// ExtrasFadeOpacity : Render only items with different paths or values
		for (GuiComponent* extra : mEntries.at(mExtrasFadeOldCursor).backgroundExtras)
		{
			if (extra->getZIndex() < lower || extra->getZIndex() >= upper)
				continue;

			if (extra->isStaticExtra())
				continue;

			std::string value = extra->getValue();
			if (extra->isKindOf<ImageComponent>() || extra->isKindOf<VideoComponent>())
			{
				if (allPaths.find(value) == allPaths.cend())
				{
					if (extra->getTag() == "background" || extra->getTag().find("bg-") == 0 || extra->getTag().find("bg_") == 0)
						extra->render(trans);
					else
					{
						auto opa = extra->getOpacity();
						extra->setOpacity(mExtrasFadeOpacity * opa);
						extra->render(trans);
						extra->setOpacity(opa);
					}
				}
				else if (extra->isKindOf<ImageComponent>() && ((ImageComponent*)extra)->isTiled() && extra->getPosition() == Vector3f::Zero() && extra->getSize() == Vector2f(Renderer::getScreenWidth(), Renderer::getScreenHeight()))
					extra->render(trans);
			}
			else if (extra->isKindOf<TextComponent>() && allValues.find(value) == allValues.cend())
			{
				auto opa = extra->getOpacity();
				extra->setOpacity(mExtrasFadeOpacity * opa);
				extra->render(trans);
				extra->setOpacity(opa);
			}
		}

		Renderer::popClipRect();
	}

	for (int i = min; i <= max; i++)
	{
		int index = i % (int)mEntries.size();
		if (index < 0)
			index += (int)mEntries.size();

		if (mExtrasFadeOpacity && (index == mExtrasFadeOldCursor || index != mCursor))
			continue;

		// Only render selected system when not showing
		if (!isShowing() && index != mCursor)
			continue;

		Vector2i size = Vector2i(Math::round(mSize.x()), Math::round(mSize.y()));

		Transform4x4f extrasTrans = trans;
		if (mExtraTransitionHorizontal) //.type == HORIZONTAL || mCarousel.type == HORIZONTAL_WHEEL)
		{
			extrasTrans.translate(Vector3f((i - mExtrasCamOffset) * mSize.x(), 0, 0));

			if (extrasTrans.translation()[0] >= 0 && extrasTrans.translation()[0] <= Renderer::getScreenWidth() && extrasTrans.translation()[0] + mSize.x() > Renderer::getScreenWidth())
				size.x() = Renderer::getScreenWidth() - extrasTrans.translation()[0];
		}
		else
		{
			extrasTrans.translate(Vector3f(0, (i - mExtrasCamOffset) * mSize.y(), 0));

			if (extrasTrans.translation()[1] >= 0 && extrasTrans.translation()[1] <= Renderer::getScreenHeight() && extrasTrans.translation()[1] + mSize.y() > Renderer::getScreenHeight())
				size.y() = Renderer::getScreenHeight() - extrasTrans.translation()[1];
		}

		auto rectExtra = Renderer::getScreenRect(extrasTrans, mSize);
		if (!Renderer::isVisibleOnScreen(rectExtra))
			continue;

		if (mExtrasFadeOpacity && mExtrasFadeOldCursor == index)
			extrasTrans = trans;

		Renderer::pushClipRect(Vector2i(Math::round(extrasTrans.translation()[0]), Math::round(extrasTrans.translation()[1])), Vector2i(Math::round(size.x()), Math::round(size.y())));

		for (GuiComponent* extra : mEntries.at(index).backgroundExtras)
		{
			if (extra->getZIndex() < lower || extra->getZIndex() >= upper)
				continue;

			// ExtrasFadeOpacity : Apply opacity only on elements that are not common with the original view
			if (mExtrasFadeOpacity && !extra->isStaticExtra())
			{
				auto xt = extrasTrans;

				// Fade Animation
				if (mExtrasFadeMove)
				{
					float mvs = 48.0f;

					if (mExtraTransitionHorizontal)
					{
						if ((mExtrasFadeOldCursor < mCursor && !(mExtrasFadeOldCursor == 0 && mCursor == mEntries.size() - 1)) ||
							(mCursor == 0 && mExtrasFadeOldCursor == mEntries.size() - 1))
							xt.translate(Vector3f((mExtrasFadeMove / mvs) * mSize.x(), 0, 0));
						else
							xt.translate(Vector3f(-(mExtrasFadeMove / mvs) * mSize.x(), 0, 0));
					}
					else
					{
						if ((mExtrasFadeOldCursor < mCursor && !(mExtrasFadeOldCursor == 0 && mCursor == mEntries.size() - 1)) ||
							(mCursor == 0 && mExtrasFadeOldCursor == mEntries.size() - 1))
							xt.translate(Vector3f(0, (mExtrasFadeMove / mvs) * mSize.y(), 0));
						else
							xt.translate(Vector3f(0, -(mExtrasFadeMove / mvs) * mSize.y(), 0));
					}
				}

				std::string value = extra->getValue();
				if (extra->isKindOf<ImageComponent>() || extra->isKindOf<VideoComponent>())
				{
					if (paths.find(value) != paths.cend())
					{
						auto opa = extra->getOpacity();
						extra->setOpacity((1.0f - mExtrasFadeOpacity) * opa);
						extra->render(extra->isStaticExtra() ? trans : xt);
						extra->setOpacity(opa);
						continue;
					}
					else if (extra->isKindOf<ImageComponent>() && ((ImageComponent*)extra)->isTiled() && extra->getPosition() == Vector3f::Zero() && extra->getSize() == Vector2f(Renderer::getScreenWidth(), Renderer::getScreenHeight()))
					{
						auto opa = extra->getOpacity();
						extra->setOpacity((1.0f - mExtrasFadeOpacity) * opa);
						extra->render(extra->isStaticExtra() ? trans : extrasTrans);
						extra->setOpacity(opa);
						continue;
					}
				}
				else if (extra->isKindOf<TextComponent>() && values.find(value) != values.cend())
				{
					auto opa = extra->getOpacity();
					extra->setOpacity((1.0f - mExtrasFadeOpacity) * opa);
					extra->render(extra->isStaticExtra() ? trans : extrasTrans);
					extra->setOpacity(opa);
					continue;
				}
			}

			if (extra->isStaticExtra())
			{
				bool popClip = false;

				if (extrasTrans.translation()[0] > Renderer::getScreenWidth())
					continue;
				else if (extrasTrans.translation()[1] > Renderer::getScreenHeight())
					continue;
				else if (extrasTrans.translation()[0] < 0)
				{
					int x = Math::round(size.x() + extrasTrans.translation()[0]);
					if (x == 0)
						continue;

					Renderer::pushClipRect(Vector2i(0, Math::round(extrasTrans.translation()[1])), Vector2i(x, Math::round(size.y())));
					popClip = true;
				}
				else if (extrasTrans.translation()[1] < 0)
				{
					int y = Math::round(size.y() + extrasTrans.translation()[1]);
					if (y == 0)
						continue;

					Renderer::pushClipRect(Vector2i(Math::round(extrasTrans.translation()[0]), 0), Vector2i(Math::round(size.x()), y));
					popClip = true;
				}

				extra->render(trans);

				if (popClip)
					Renderer::popClipRect();
			}
			else
				extra->render(extrasTrans);
		}

		Renderer::popClipRect();
	}

	Renderer::popClipRect();
}

// Populate the system carousel with the legacy values
void SystemView::getDefaultElements()
{
	// Transitions
	mExtraTransitionType = "";
	mExtraTransitionSpeed = 500.0f;
	mExtraTransitionHorizontal = true;

	// Carousel
	mCarousel.setZIndex(40);
	mCarousel.setDefaultZIndex(40);
	mCarousel.setSize(mSize.x(), 0.2325f * mSize.y());
	mCarousel.setPosition(0.0f, 0.5f * (mSize.y() - mCarousel.getSize().y()));

	auto carousel = mCarousel.asCarousel();
	if (carousel)
		carousel->setDefaultBackground(0xFFFFFFD8, 0xFFFFFFD8, true);

	// System Info Bar
	mSystemInfo.setSize(mSize.x(), mSystemInfo.getFont()->getLetterHeight() * 2.2f);
	mSystemInfo.setPosition(0, (mCarousel.getPosition().y() + mCarousel.getSize().y() - 0.2f));
	mSystemInfo.setBackgroundColor(0xDDDDDDD8);
	mSystemInfo.setRenderBackground(true);
	mSystemInfo.setFont(Font::get((int)(0.035f * mSize.y()), Font::getDefaultPath()));
	mSystemInfo.setColor(0x000000FF);
	mSystemInfo.setZIndex(50);
	mSystemInfo.setDefaultZIndex(50);

	for (auto sb : mStaticBackgrounds)
		delete sb;

	mStaticBackgrounds.clear();
}

void SystemView::getCarouselFromTheme(const ThemeData::ThemeElement* elem)
{
	if (elem->has("systemInfoDelay"))
		mSystemInfoDelay = elem->get<float>("systemInfoDelay");

	if (elem->has("systemInfoCountOnly"))
		mSystemInfoCountOnly = elem->get<bool>("systemInfoCountOnly");
}

void SystemView::onShow()
{
	GuiComponent::onShow();

	mCarousel.onShow();

	activateExtras(mCarousel.getCursorIndex());
	updateTimeBindings(true);

	for (auto sb : mStaticBackgrounds)
		sb->onShow();

	if (getSelected() != nullptr)
		TextToSpeech::getInstance()->say(getSelected()->getFullName());
}

void SystemView::onHide()
{
	setRowFocus("");
	NowPlaying::barShown = false;

	GuiComponent::onHide();

	mCarousel.onHide();

	updateExtras([this](GuiComponent* p) { p->onHide(); });

	for (auto sb : mStaticBackgrounds)
		sb->onHide();
}

void SystemView::onScreenSaverActivate()
{
	mScreensaverActive = true;
	updateExtras([this](GuiComponent* p) { p->onScreenSaverActivate(); });

	for (auto sb : mStaticBackgrounds)
		sb->onScreenSaverActivate();
}

void SystemView::onScreenSaverDeactivate()
{
	mScreensaverActive = false;
	updateExtras([this](GuiComponent* p) { p->onScreenSaverDeactivate(); });

	for (auto sb : mStaticBackgrounds)
		sb->onScreenSaverDeactivate();
}

void SystemView::topWindow(bool isTop)
{
	mDisable = !isTop;
	updateExtras([this, isTop](GuiComponent* p) { p->topWindow(isTop); });

	for (auto sb : mStaticBackgrounds)
		sb->topWindow(isTop);
}

void SystemView::updateExtras(const std::function<void(GuiComponent*)>& func)
{
	for (auto& entry : mEntries)
		for (auto extra : entry.backgroundExtras)
			func(extra);
}

void SystemView::activateExtras(int cursor, bool activate)
{
	if (cursor < 0 || cursor >= mEntries.size())
		return;


	bool show = activate && isShowing() && !mScreensaverActive && !mDisable;

	if (show)
		preloadExtraNeighbours(cursor);

	SystemViewData& data = mEntries.at(cursor);
	for (unsigned int j = 0; j < data.backgroundExtras.size(); j++)
	{
		GuiComponent* extra = data.backgroundExtras[j];

		if (show && activate)
		{
			ensureTexture(extra, TextureLoadMode::STANDARD);

			// A row item that lost the focus keeps its finished "unfocus" storyboard, and onShow() restarts the
			// selected storyboard : drop it first, or the item would play its focus change again each time its
			// system comes back into view
			std::string rowId = getRowItemId(extra->getTag());
			if (!rowId.empty() && (rowId != mRowFocus || cursor != mCarousel.getCursorIndex()))
				clearRowStoryboard(extra);

			extra->onShow();
		}
		else
			extra->onHide();
	}

	setExtraRequired(data, activate);

}

SystemData* SystemView::getActiveSystem()
{
	int mCursor = mCarousel.getCursorIndex();
	if (mCursor < 0 || mCursor >= mEntries.size())
		return nullptr;

	return mEntries[mCursor].object;
}

bool SystemView::hitTest(int x, int y, Transform4x4f& parentTransform, std::vector<GuiComponent*>* pResult)
{
	bool ret = GuiComponent::hitTest(x, y, parentTransform, pResult);

	int mCursor = mCarousel.getCursorIndex();
	if (mCursor < 0 || mCursor >= mEntries.size())
		return ret;

	Transform4x4f trans = getTransform() * parentTransform;

	for (auto extra : mEntries[mCursor].backgroundExtras)
		ret |= extra->hitTest(x, y, trans, pResult);

	ret |= mCarousel.hitTest(x, y, trans, pResult);
	
	return ret;
}

bool SystemView::onMouseClick(int button, bool pressed, int x, int y)
{
	if (mCarousel.onMouseClick(button, pressed, x, y))
		return true;

	if (button == 2 && pressed)
		showQuickSearch();
	else if (button == 3 && pressed)
		showNavigationBar();

	return true;
}

void SystemView::onMouseMove(int x, int y)
{
	mCarousel.onMouseMove(x, y);
}

bool SystemView::onMouseWheel(int delta)
{
	return mCarousel.onMouseWheel(delta);
}

bool SystemView::onAction(const std::string& action)
{
	if (action == "netplay")
	{
		showNetplay();
		return true;
	}

	if (action == "navigationbar" || action == "back")
	{
		showNavigationBar();
		return true;
	}

	if (action == "search")
	{
		showQuickSearch();
		return true;
	}

	if (action == "launch" || action == "open")
	{
		mCarousel.stopScrolling();
		ViewController::get()->goToGameList(getSelected());
		return true;
	}

	if (action == "random")
	{
		mCarousel.setCursor(SystemData::getRandomSystem());
		return true;
	}

	if (action == "prev")
	{
		mCarousel.moveSelectionBy(-1);
		return true;
	}

	if (action == "next")
	{
		mCarousel.moveSelectionBy(1);
		return true;
	}

	if (action == "cheevos")
	{
		if (SystemConf::getInstance()->getBool("global.retroachievements") && !Settings::getInstance()->getBool("RetroachievementsMenuitem") && SystemConf::getInstance()->get("global.retroachievements.username") != "")
		{
			if (ApiSystem::getInstance()->getIpAddress() == "NOT CONNECTED")
				mWindow->pushGui(new GuiMsgBox(mWindow, _("YOU ARE NOT CONNECTED TO A NETWORK"), _("OK"), nullptr));
			else
				GuiRetroAchievements::show(mWindow);
		}

		return true;
	}

	return false;
}

int SystemView::getCursorIndex()
{
	return mCarousel.getCursorIndex();
}

std::vector<SystemData*> SystemView::getObjects()
{
	return mCarousel.getObjects();
}
