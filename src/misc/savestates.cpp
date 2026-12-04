#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <assert.h>
#include <string>
#include <cstring>
#include <fstream>
#include <chrono>
#include <map>
#include <sstream>
#include <iterator>
#include "SDL.h"
#include "menu.h"
#include "shell.h"
#include "cross.h"
#include "render.h"
#include "mapper.h"
#include "control.h"
#include "logging.h"
#include "mixer.h"
#include "build_timestamp.h"
#ifdef WIN32
#include "direct.h"
#endif
#if defined (__OpenBSD__) || defined (__APPLE__)
#else
#include <malloc.h>
#endif
#if defined(unix) || defined(__APPLE__)
# include <utime.h>
#endif

#define MAXU32 0xffffffff
#include "zip.h"
#include "unzip.h"
#include "ioapi.h"
#include "vs/zlib/contrib/minizip/zip.c"
#include "vs/zlib/contrib/minizip/unzip.c"
#include "vs/zlib/contrib/minizip/ioapi.c"
#include "zipcppstdbuf.h"
#if !defined(HX_DOS)
#include "../libs/tinyfiledialogs/tinyfiledialogs.h"
#endif

#ifdef C_SDL2
extern SDL_AudioDeviceID SDL2_AudioDevice; /* valid IDs are 2 or higher, 1 for compat, 0 is never a valid ID */
#endif

extern unsigned int page;
extern int autosave_last[10], autosave_count;
extern std::string autosave_name[10], savefilename;
extern bool use_save_file, clearline, dos_kernel_disabled;
bool auto_save_state=false;
bool noremark_save_state = false;
bool force_load_state = false;
std::string saveloaderr="";

/* The state format, independent of the release version string.  A rebuild of
 * the same release (this fork, for one) can change a component's byte layout,
 * and a state loaded across that silently misreads every later component.
 * Bumped when the fork stopped writing the paging TLB. */
static const char *SAVESTATE_FORMAT = "2";

#if C_REMOTEDEBUG
// Async save/load state request mechanism for QMP
#include <atomic>
#include <mutex>
#include <condition_variable>

enum class SaveStateRequest { NONE, SAVE, LOAD, SAVE_MEM, LOAD_MEM, DROP_MEM, WRITE_MEM, READ_MEM };
static std::atomic<SaveStateRequest> pending_savestate_request{SaveStateRequest::NONE};
static std::string pending_savestate_path;
static std::string savestate_result_error;
static std::atomic<bool> savestate_request_complete{false};
static std::mutex savestate_mutex;
static std::condition_variable savestate_cv;

/* The save/load failure paths report through notifyError(), which opens a
 * modal message box. A modal dialog blocks the emulation thread until a human
 * dismisses it, and under a headless video driver nobody ever can: the
 * emulator then stops executing, stops answering GDB and QMP, and never
 * recovers. While a remote-debug request is being serviced the message is
 * captured here instead and handed back to the requesting client as the
 * command's error. Only the remote-driven path is affected; an interactive
 * save or load still shows the dialog. */
static bool savestate_suppress_dialogs = false;
static std::string savestate_suppressed_error;

namespace {
	struct SaveStateDialogSuppressor {
		SaveStateDialogSuppressor() {
			savestate_suppressed_error.clear();
			savestate_suppress_dialogs = true;
		}
		~SaveStateDialogSuppressor() {
			savestate_suppress_dialogs = false;
		}
	};
}
#endif
void refresh_slots(void);
void GFX_LosingFocus(void), GFX_ReleaseMouse(void), MAPPER_ReleaseAllKeys(void), resetFontSize(void);
bool systemmessagebox(char const * aTitle, char const * aMessage, char const * aDialogType, char const * aIconType, int aDefaultButton);
extern std::string working_dir;

namespace
{
	std::string getTime(bool date=false)
	{
		const time_t current = time(NULL);
		tm* timeinfo;
		timeinfo = localtime(&current); //convert to local time
		char buffer[80];
		if (date)
			::strftime(buffer, 80, "%Y-%m-%d %H:%M", timeinfo);
		else
			::strftime(buffer, 50, "%H:%M:%S", timeinfo);
		return buffer;
	}

	std::string getType() {
		switch (machine) {
			case MCH_HERC:
				return "MCH_HERC";
			case MCH_CGA:
				return "MCH_CGA";
			case MCH_OLIVETTI:
				return "MCH_OLIVETTI";
			case MCH_3270PC:
				return "MCH_3270PC";
			case MCH_TANDY:
				return "MCH_TANDY";
			case MCH_PCJR:
				return "MCH_PCJR";
			case MCH_EGA:
				return "MCH_EGA";
			case MCH_VGA:
				return "MCH_VGA";
			case MCH_AMSTRAD:
				return "MCH_AMSTRAD";
			case MCH_PC98:
				return "MCH_PC98";
			case MCH_FM_TOWNS:
				return "MCH_FM_TOWNS";
			case MCH_MCGA:
				return "MCH_MCGA";
			case MCH_MDA:
				return "MCH_MDA";
			default:
				return "MCH_OTHER";
		}
	}

	size_t GetGameState();

	class SlotPos
	{
		public:
			SlotPos() : slot(0) {}

			void next()
			{
				++slot;
				slot %= SaveState::SLOT_COUNT*SaveState::MAX_PAGE;
				if (page!=GetGameState()/SaveState::SLOT_COUNT) {
					page=(unsigned int)GetGameState()/SaveState::SLOT_COUNT;
					refresh_slots();
				}
			}

			void previous()
			{
				slot += SaveState::SLOT_COUNT*SaveState::MAX_PAGE - 1;
				slot %= SaveState::SLOT_COUNT*SaveState::MAX_PAGE;
				if (page!=GetGameState()/SaveState::SLOT_COUNT) {
					page=(unsigned int)GetGameState()/SaveState::SLOT_COUNT;
					refresh_slots();
				}
			}

			void set(int value)
			{
				slot = value;
			}

			operator size_t() const
			{
				return slot;
			}
		private:
			size_t slot;
	};

	SlotPos currentSlot;

	void notifyError(const std::string& message, bool log=true)
	{
		if (log) LOG_MSG("%s",message.c_str());
#if C_REMOTEDEBUG
		if (savestate_suppress_dialogs) {
			/* Never block the emulation thread on a dialog for a request that
			 * arrived over the wire: keep the first message for the client. */
			if (savestate_suppressed_error.empty()) savestate_suppressed_error = message;
			return;
		}
#endif
		systemmessagebox("Error",message.c_str(),"ok","error", 1);
	}

	size_t GetGameState(void) {
		return currentSlot;
	}

	void SetGameState(int value) {
		char name[6]="slot0";
		name[4]='0'+(char)(currentSlot%SaveState::SLOT_COUNT);
		mainMenu.get_item(name).check(false).refresh_item(mainMenu);
		currentSlot.set(value);
		if (page!=currentSlot/SaveState::SLOT_COUNT) {
			page=(unsigned int)(currentSlot/SaveState::SLOT_COUNT);
			refresh_slots();
		}
		name[4]='0'+(char)(currentSlot%SaveState::SLOT_COUNT);
		mainMenu.get_item(name).check(true).refresh_item(mainMenu);
		const bool emptySlot = SaveState::instance().isEmpty(currentSlot);
		LOG_MSG("Active save slot: %d %s", (int)currentSlot + 1,  emptySlot ? "[Empty]" : "");
	}

	void SaveGameState(bool pressed) {
		if (!pressed) return;

		GFX_LosingFocus();

		try
		{
			//LOG_MSG("Saving state to slot: %d", (int)currentSlot + 1);
			SaveState::instance().save(currentSlot);
			if (page!=GetGameState()/SaveState::SLOT_COUNT)
				SetGameState((int)currentSlot);
			else
				refresh_slots();
		}
		catch (const SaveState::Error& err)
		{
			notifyError(err);
		}
	}


	void LoadGameState(bool pressed) {
		if (!pressed) return;

		//    if (SaveState::instance().isEmpty(currentSlot))
		//    {
		//        LOG_MSG("[%s]: State %d is empty!", getTime().c_str(), currentSlot + 1);
		//        return;
		//    }

		try
		{
			//LOG_MSG("Loading state from slot: %d", (int)currentSlot + 1);
			SaveState::instance().load(currentSlot);
#if defined(USE_TTF)
			if (ttf.inUse) resetFontSize();
#endif
		}
		catch (const SaveState::Error& err)
		{
			notifyError(err);
		}
	}

	void NextSaveSlot(bool pressed) {
		if (!pressed) return;

		char name[6]="slot0";
		name[4]='0'+(char)(currentSlot%SaveState::SLOT_COUNT);
		mainMenu.get_item(name).check(false).refresh_item(mainMenu);
		currentSlot.next();
		if (currentSlot/SaveState::SLOT_COUNT==page) {
			name[4]='0'+(char)(currentSlot%SaveState::SLOT_COUNT);
			mainMenu.get_item(name).check(true).refresh_item(mainMenu);
		}

		const bool emptySlot = SaveState::instance().isEmpty(currentSlot);
		LOG_MSG("Active save slot: %d %s", (int)currentSlot + 1, emptySlot ? "[Empty]" : "");
	}

	void PreviousSaveSlot(bool pressed) {
		if (!pressed) return;

		char name[6]="slot0";
		name[4]='0'+(char)(currentSlot%SaveState::SLOT_COUNT);
		mainMenu.get_item(name).check(false).refresh_item(mainMenu);
		currentSlot.previous();
		if (currentSlot/SaveState::SLOT_COUNT==page) {
			name[4]='0'+(char)(currentSlot%SaveState::SLOT_COUNT);
			mainMenu.get_item(name).check(true).refresh_item(mainMenu);
		}

		const bool emptySlot = SaveState::instance().isEmpty(currentSlot);
		LOG_MSG("Active save slot: %d %s", (int)currentSlot + 1, emptySlot ? "[Empty]" : "");
	}

	void LastAutoSaveSlot(bool pressed) {
		if (!pressed) return;
		int index=0;
		for (int i=1; i<10&&i<=autosave_count; i++) if (autosave_name[i].size()&&!strcasecmp(RunningProgram.c_str(), autosave_name[i].c_str())) index=i;
		if (autosave_last[index]<1) return;

		char name[6]="slot0";
		name[4]='0'+(char)(currentSlot%SaveState::SLOT_COUNT);
		mainMenu.get_item(name).check(false).refresh_item(mainMenu);
		currentSlot.set(autosave_last[index]-1);
		if (page!=currentSlot/SaveState::SLOT_COUNT) {
			page=(unsigned int)(currentSlot/SaveState::SLOT_COUNT);
			refresh_slots();
		}
		name[4]='0'+(char)(currentSlot%SaveState::SLOT_COUNT);
		mainMenu.get_item(name).check(true).refresh_item(mainMenu);

		const bool emptySlot = SaveState::instance().isEmpty(currentSlot);
		LOG_MSG("Active save slot: %d %s", (int)currentSlot + 1, emptySlot ? "[Empty]" : "");
	}
}

std::string GetPlatform(bool save) {
	char platform[30];
	strcpy(platform, 
#if defined(HX_DOS)
			"DOS "
#elif defined(__MINGW32__)
			"MinGW "
#elif defined(WIN32)
			"Windows "
#elif defined(LINUX)
			"Linux "
#elif unix
			"Unix "
#elif defined(MACOSX)
			"macOS "
#elif defined(OS2)
			"OS/2 "
#else
			save?"Other ":""
#endif
	      );
	if (!save) strcat(platform, (std::string(SDL_STRING)+", ").c_str());
#if defined(_M_X64) || defined (_M_AMD64) || defined (_M_ARM64) || defined (_M_IA64) || defined(__ia64__) || defined(__LP64__) || defined(_WIN64) || defined(__x86_64__) || defined(__aarch64__) || defined(__powerpc64__)
	strcat(platform, "64");
#else
	strcat(platform, "32");
#endif
	strcat(platform, save?"-bit build":"-bit");
	return std::string(platform);
}

size_t GetGameState_Run(void) { return GetGameState(); }
void SetGameState_Run(int value) { SetGameState(value); }
void SaveGameState_Run(void) { SaveGameState(true); }
void LoadGameState_Run(void) { LoadGameState(true); }
void NextSaveSlot_Run(void) { NextSaveSlot(true); }
void PreviousSaveSlot_Run(void) { PreviousSaveSlot(true); }
void LastAutoSaveSlot_Run(void) { LastAutoSaveSlot(true); }

#if C_REMOTEDEBUG
void GDB_WakeHalted();
// Request save state to file (called from QMP thread)
void SAVESTATE_RequestSave(const std::string& filepath) {
    std::lock_guard<std::mutex> lock(savestate_mutex);
    pending_savestate_path = filepath;
    savestate_result_error.clear();
    savestate_request_complete.store(false);
    pending_savestate_request.store(SaveStateRequest::SAVE);
    GDB_WakeHalted();
}

/* A savestate zip held in memory: load() reads one (loadstate with
 * "data"), save() writes one (savestate without a file: savestate_to_memory)
 * through these minizip I/O functions instead of a file. */
static std::string savestate_load_data;
static std::string savestate_save_data;
static bool savestate_to_memory = false;
struct MemZip { std::string* data; ZPOS64_T pos; };
static voidpf ZCALLBACK memzip_open(voidpf opaque, const void*, int) {
    return new MemZip{static_cast<std::string*>(opaque), 0};
}
static uLong ZCALLBACK memzip_read(voidpf, voidpf stream, void* buf, uLong size) {
    MemZip* z = static_cast<MemZip*>(stream);
    const ZPOS64_T left = z->pos < z->data->size() ? z->data->size() - z->pos : 0;
    const uLong n = (uLong)std::min<ZPOS64_T>(size, left);
    memcpy(buf, z->data->data() + z->pos, n);
    z->pos += n;
    return n;
}
static uLong ZCALLBACK memzip_write(voidpf, voidpf stream, const void* buf, uLong size) {
    MemZip* z = static_cast<MemZip*>(stream);
    if (z->pos + size > z->data->size()) z->data->resize((size_t)(z->pos + size));
    memcpy(&(*z->data)[(size_t)z->pos], buf, size);
    z->pos += size;
    return size;
}
static ZPOS64_T ZCALLBACK memzip_tell(voidpf, voidpf stream) {
    return static_cast<MemZip*>(stream)->pos;
}
static long ZCALLBACK memzip_seek(voidpf, voidpf stream, ZPOS64_T offset, int origin) {
    MemZip* z = static_cast<MemZip*>(stream);
    ZPOS64_T to;
    switch (origin) {
    case ZLIB_FILEFUNC_SEEK_SET: to = offset; break;
    case ZLIB_FILEFUNC_SEEK_CUR: to = z->pos + offset; break;
    case ZLIB_FILEFUNC_SEEK_END: to = z->data->size() + offset; break;
    default: return -1;
    }
    if (to > z->data->size()) return -1;
    z->pos = to;
    return 0;
}
static int ZCALLBACK memzip_close(voidpf, voidpf stream) {
    delete static_cast<MemZip*>(stream);
    return 0;
}
static int ZCALLBACK memzip_error(voidpf, voidpf) { return 0; }

// Request load state from file (called from QMP thread); with ``data`` (a
// savestate zip's bytes) the file is not read
void SAVESTATE_RequestLoad(const std::string& filepath, std::string data) {
    std::lock_guard<std::mutex> lock(savestate_mutex);
    savestate_load_data = std::move(data);
    pending_savestate_path = filepath;
    savestate_result_error.clear();
    savestate_request_complete.store(false);
    pending_savestate_request.store(SaveStateRequest::LOAD);
    GDB_WakeHalted();
}

// In-memory slot requests (called from QMP thread)
static std::string pending_savestate_base;
static std::string pending_savestate_file;
static std::string pending_savestate_data;  // read with no file: the slot's bytes
static std::string savestate_result_data;   // write with no file: the slot's bytes
static bool pending_savestate_check = true;
static size_t savestate_result_bytes = 0;
void SAVESTATE_RequestMem(const std::string& op, const std::string& name,
                          const std::string& base, const std::string& file,
                          bool check, std::string data) {
    std::lock_guard<std::mutex> lock(savestate_mutex);
    pending_savestate_path = name;
    pending_savestate_base = base;
    pending_savestate_file = file;
    pending_savestate_data = std::move(data);
    savestate_result_data.clear();
    pending_savestate_check = check;
    savestate_result_error.clear();
    savestate_result_bytes = 0;
    savestate_request_complete.store(false);
    pending_savestate_request.store(op == "save"    ? SaveStateRequest::SAVE_MEM
                                    : op == "load"  ? SaveStateRequest::LOAD_MEM
                                    : op == "write" ? SaveStateRequest::WRITE_MEM
                                    : op == "read"  ? SaveStateRequest::READ_MEM
                                                    : SaveStateRequest::DROP_MEM);
    GDB_WakeHalted();
}

size_t SAVESTATE_LastBytes() {
    std::lock_guard<std::mutex> lock(savestate_mutex);
    return savestate_result_bytes;
}

std::string SAVESTATE_TakeData() {
    std::lock_guard<std::mutex> lock(savestate_mutex);
    std::string out;
    out.swap(savestate_result_data);
    return out;
}

// Check if request is still pending
bool SAVESTATE_IsPending() {
    return pending_savestate_request.load() != SaveStateRequest::NONE;
}

// Check if request is complete and get error (empty string = success)
bool SAVESTATE_IsComplete(std::string& error_out) {
    if (savestate_request_complete.load()) {
        std::lock_guard<std::mutex> lock(savestate_mutex);
        error_out = savestate_result_error;
        return true;
    }
    return false;
}

// Wait until the emulation thread has serviced the last request.  QMP used to
// poll SAVESTATE_IsPending() every 100 ms, which put a 100 ms floor under
// every save and load; the completion signal was already there.
bool SAVESTATE_WaitForCompletion(std::string& error_out, int timeout_ms) {
    std::unique_lock<std::mutex> lock(savestate_mutex);
    if (!savestate_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                               [] { return savestate_request_complete.load(); })) {
        return false;
    }
    error_out = savestate_result_error;
    return true;
}

// Called from main loop to process pending save/load requests
bool SAVESTATE_CheckPendingRequest() {
    SaveStateRequest req = pending_savestate_request.load();
    if (req == SaveStateRequest::NONE) {
        return false;
    }

    std::string filepath;
    {
        std::lock_guard<std::mutex> lock(savestate_mutex);
        filepath = pending_savestate_path;
    }

    // Set up to use file instead of slot, and disable dialogs
    std::string old_savefilename = savefilename;
    bool old_use_save_file = use_save_file;
    bool old_noremark_save_state = noremark_save_state;
    bool old_force_load_state = force_load_state;
    savefilename = filepath;
    use_save_file = true;
    noremark_save_state = true;   // Skip the save remark dialog
    force_load_state = true;      // Skip load compatibility dialogs

    /* SaveState::save()/load() report most failures by calling notifyError()
     * rather than by throwing, so the catch blocks below are not enough on
     * their own: without this the emulation thread parks on a modal dialog
     * that no automated client can dismiss. Suppression ends when this
     * function returns. */
    SaveStateDialogSuppressor no_dialogs;

    std::string base, slot_file, slot_data, out_data;
    bool check = true;
    {
        std::lock_guard<std::mutex> lock(savestate_mutex);
        base = pending_savestate_base;
        slot_file = pending_savestate_file;
        slot_data.swap(pending_savestate_data);
        check = pending_savestate_check;
    }
    size_t bytes = 0;
    std::string error;
    try {
        if (req == SaveStateRequest::SAVE_MEM) {
            SaveState::instance().saveMem(filepath, base);
            bytes = SaveState::instance().memBytes(filepath);
        } else if (req == SaveStateRequest::LOAD_MEM) {
            SaveState::instance().loadMem(filepath);
            bytes = SaveState::instance().memBytes(filepath);
        } else if (req == SaveStateRequest::DROP_MEM) {
            SaveState::instance().dropMem(filepath);
        } else if (req == SaveStateRequest::WRITE_MEM) {
            if (slot_file.empty())
                out_data = SaveState::instance().encodeMem(filepath);
            else
                SaveState::instance().writeMem(filepath, slot_file);
            bytes = SaveState::instance().memBytes(filepath);
        } else if (req == SaveStateRequest::READ_MEM) {
            if (slot_file.empty())
                SaveState::instance().decodeMem(filepath, slot_data, base, check, "the data");
            else
                SaveState::instance().readMem(filepath, slot_file, base, check);
            bytes = SaveState::instance().memBytes(filepath);
        } else if (req == SaveStateRequest::SAVE) {
            // no file: the zip in memory, handed back as the reply's data
            savestate_to_memory = filepath.empty();
            LOG_MSG("SAVESTATE: Saving to %s", savestate_to_memory ? "data" : filepath.c_str());
            SaveState::instance().save(0);  // Slot doesn't matter when use_save_file is true
            if (savestate_to_memory) {
                savestate_to_memory = false;
                out_data.swap(savestate_save_data);
                std::string().swap(savestate_save_data);
                bytes = out_data.size();
            }
        } else if (req == SaveStateRequest::LOAD) {
            LOG_MSG("SAVESTATE: Loading from file: %s", filepath.c_str());
            if (!GFX_IsFullscreen() && render.aspect) GFX_LosingFocus();
            SaveState::instance().load(0);
#if defined(USE_TTF)
            if (ttf.inUse) resetFontSize();
#endif
        }
        if (req == SaveStateRequest::LOAD) {
            std::lock_guard<std::mutex> lock(savestate_mutex);
            std::string().swap(savestate_load_data);
        }
    } catch (const SaveState::Error& err) {
        error = err;
        LOG_MSG("SAVESTATE: Error: %s", err.c_str());
    } catch (const std::exception& e) {
        error = e.what();
        LOG_MSG("SAVESTATE: Exception: %s", e.what());
    } catch (...) {
        error = "Unknown exception";
        LOG_MSG("SAVESTATE: Unknown exception caught");
    }
    if (error.empty() && !savestate_suppressed_error.empty())
        error = savestate_suppressed_error;
    // A slot operation copies the machine through string buffers (guest RAM
    // alone ~16 MB, a stream growing by doubling, diffs and loads copying
    // again): freed, glibc keeps those pages -- hand them back now.  (macOS
    // keeps them in its large-block cache, which no call empties: rekit
    // starts the emulator with MallocLargeCache=0.)
#if defined(__GLIBC__)
    if (req == SaveStateRequest::SAVE_MEM || req == SaveStateRequest::LOAD_MEM ||
        req == SaveStateRequest::DROP_MEM || req == SaveStateRequest::WRITE_MEM ||
        req == SaveStateRequest::READ_MEM)
        malloc_trim(0);
#endif

    // Restore previous settings
    savefilename = old_savefilename;
    use_save_file = old_use_save_file;
    noremark_save_state = old_noremark_save_state;
    force_load_state = old_force_load_state;

    // Signal completion
    {
        std::lock_guard<std::mutex> lock(savestate_mutex);
        savestate_result_error = error;
        savestate_result_bytes = bytes;
        savestate_result_data.swap(out_data);
    }
    pending_savestate_request.store(SaveStateRequest::NONE);
    savestate_request_complete.store(true);
    savestate_cv.notify_all();

    return true;
}
#endif

void ShowStateInfo(bool pressed) {
	if (!pressed) return;
	std::string message = "Save to: "+(use_save_file&&savefilename.size()?"File "+savefilename:"Slot "+std::to_string(GetGameState_Run()+1))+"\n"+SaveState::instance().getName(GetGameState_Run(), true);
	systemmessagebox("Saved state information", message.c_str(), "ok","info", 1);
}

void AddSaveStateMapper() {
	DOSBoxMenu::item *item;
	MAPPER_AddHandler(SaveGameState, MK_s, MMODHOST,"savestate","Save state", &item);
	item->set_text("Save state");
	MAPPER_AddHandler(LoadGameState, MK_l, MMODHOST,"loadstate","Load state", &item);
	item->set_text("Load state");
	MAPPER_AddHandler(ShowStateInfo, MK_nothing, 0,"showstate","Display state info", &item);
	item->set_text("Display state information");
	MAPPER_AddHandler(PreviousSaveSlot, MK_comma, MMODHOST,"prevslot","Previous save slot", &item);
	item->set_text("Select previous slot");
	MAPPER_AddHandler(NextSaveSlot, MK_period, MMODHOST,"nextslot","Next save slot", &item);
	item->set_text("Select next slot");
}

#ifndef WIN32
char* itoa(int value, char* str, int radix) {
	/**
	 * C++ version 0.4 char* style "itoa":
	 * Written by LukÃ¡s Chmela
	 * Released under GPLv3.
	 */
	// check that the radix if valid
	if (radix < 2 || radix > 36) { *str = '\0'; return str; }

	char* ptr = str, *ptr1 = str, tmp_char;
	int tmp_value;

	do {
		tmp_value = value;
		value /= radix;
		*ptr++ = "zyxwvutsrqponmlkjihgfedcba9876543210123456789abcdefghijklmnopqrstuvwxyz" [35 + (tmp_value - value * radix)];
	} while ( value );

	// Apply negative sign
	if (tmp_value < 0) *ptr++ = '-';
	*ptr-- = '\0';
	while(ptr1 < ptr) {
		tmp_char = *ptr;
		*ptr--= *ptr1;
		*ptr1++ = tmp_char;
	}
	return str;
}
#endif

SaveState& SaveState::instance() {
	static SaveState singleton;
	return singleton;
}

void SaveState::registerComponent(const std::string& uniqueName, Component& comp) {
	components.insert(std::make_pair(uniqueName, CompData(comp)));
}

#define CASESENSITIVITY (0)
#define MAXFILENAME (256)

void zipSetCurrentTime(zip_fileinfo &zi) {
	zi.dosDate = 0;
	zi.internal_fa = 0;
	zi.external_fa = 0;
	zi.tmz_date.tm_sec = 0;
	zi.tmz_date.tm_min = 0;
	zi.tmz_date.tm_hour = 0;
	zi.tmz_date.tm_mday = 0;
	zi.tmz_date.tm_mon = 0;
	zi.tmz_date.tm_year = 0;

	time_t tm_t = time(NULL);
	struct tm* filedate = localtime(&tm_t);
	if (filedate != NULL) {
		zi.tmz_date.tm_sec  = filedate->tm_sec;
		zi.tmz_date.tm_min  = filedate->tm_min;
		zi.tmz_date.tm_hour = filedate->tm_hour;
		zi.tmz_date.tm_mday = filedate->tm_mday;
		zi.tmz_date.tm_mon  = filedate->tm_mon;
		zi.tmz_date.tm_year = filedate->tm_year;
	}
}

#ifdef __APPLE__
// In darwin and perhaps other BSD variants off_t is a 64 bit value, hence no need for specific 64 bit functions
#define FOPEN_FUNC(filename, mode) fopen(filename, mode)
#define FTELLO_FUNC(stream) ftello(stream)
#define FSEEKO_FUNC(stream, offset, origin) fseeko(stream, offset, origin)
#else
#define FOPEN_FUNC(filename, mode) fopen64(filename, mode)
#define FTELLO_FUNC(stream) ftello64(stream)
#define FSEEKO_FUNC(stream, offset, origin) fseeko64(stream, offset, origin)
#endif

int flagged_backup(char *zip);
int flagged_restore(char* zip);

int zipOutOpenFile(zipFile zf,const char *zfname,zip_fileinfo &zi,const bool compress) {
	const int opt_compress_level = compress ? 9 : 0;

	return zipOpenNewFileInZip3_64(zf,zfname,&zi,
		NULL,0,NULL,0,NULL/* comment*/,
		(opt_compress_level != 0) ? Z_DEFLATED : 0,
		opt_compress_level,0,
		-MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY,
		NULL/*password*/,0/*crcFile*/,1/*zip64*/);
}

// ---- in-memory slots ------------------------------------------------------
namespace {
struct MemSlot {
    std::string base;                          // empty: full
    std::map<std::string, std::string> comps;  // component -> bytes (or diff)
    size_t bytes = 0;
    uint64_t fp = 0;  // fingerprint: the base's, then the stored bytes (FNV-1a)
};
std::map<std::string, MemSlot> mem_slots;
const size_t MEM_PAGE = 4096;

void put32(std::string& out, uint32_t v) {
    char b[4] = {char(v), char(v >> 8), char(v >> 16), char(v >> 24)};
    out.append(b, 4);
}
uint32_t get32(const std::string& in, size_t at) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(in.data() + at);
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

/* full as a diff against base: its size, then (offset, length, bytes) for
 * every MEM_PAGE-sized run that differs (or lies past base's end). */
std::string diff_encode(const std::string& base, const std::string& full) {
    std::string out;
    put32(out, uint32_t(full.size()));
    for (size_t off = 0; off < full.size(); off += MEM_PAGE) {
        size_t len = std::min(MEM_PAGE, full.size() - off);
        if (off + len <= base.size() && memcmp(full.data() + off, base.data() + off, len) == 0)
            continue;
        put32(out, uint32_t(off));
        put32(out, uint32_t(len));
        out.append(full, off, len);
    }
    return out;
}

const uint64_t FNV_OFFSET = 1469598103934665603ULL;

uint64_t fnv(uint64_t h, const void* data, size_t n) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* What identifies a slot's state across emulators: its base's fingerprint,
 * then every stored component (name, size, bytes).  The same full state
 * saved by two emulators fingerprints the same, and so do diffs of the same
 * states against it. */
uint64_t slot_fingerprint(const MemSlot& slot, uint64_t base_fp) {
    uint64_t h = fnv(FNV_OFFSET, &base_fp, sizeof(base_fp));
    for (const auto& c : slot.comps) {
        h = fnv(h, c.first.data(), c.first.size());
        uint64_t n = c.second.size();
        h = fnv(h, &n, sizeof(n));
        h = fnv(h, c.second.data(), c.second.size());
    }
    return h;
}

std::string diff_apply(const std::string& base, const std::string& diff) {
    std::string out(base);
    out.resize(get32(diff, 0));
    for (size_t at = 4; at + 8 <= diff.size();) {
        uint32_t off = get32(diff, at), len = get32(diff, at + 4);
        at += 8;
        memcpy(&out[off], diff.data() + at, len);
        at += len;
    }
    return out;
}
typedef std::map<std::string, std::string> Comps;

/* Slot ``name``'s components whole: a full slot's own (no copy), a diff's
 * applied to its base's, down the chain (``holder`` keeps them). */
const Comps& full_comps(const std::string& name, Comps& holder, int depth = 0) {
    if (depth > 256) throw SaveState::Error("memory slot chain too deep at '" + name + "'");
    auto it = mem_slots.find(name);
    if (it == mem_slots.end()) throw SaveState::Error("no memory slot '" + name + "'");
    const MemSlot& slot = it->second;
    if (slot.base.empty()) return slot.comps;
    Comps base_holder;
    const Comps& base = full_comps(slot.base, base_holder, depth + 1);
    holder.clear();
    for (const auto& c : slot.comps) {
        auto bc = base.find(c.first);
        holder[c.first] = diff_apply(bc == base.end() ? std::string() : bc->second, c.second);
    }
    return holder;
}

void refuse_if_base(const std::string& name) {
    for (const auto& s : mem_slots)
        if (s.second.base == name)
            throw SaveState::Error("slot '" + name + "' is the base of '" + s.first + "'");
}

void put64(std::string& out, uint64_t v) {
    put32(out, uint32_t(v));
    put32(out, uint32_t(v >> 32));
}
uint64_t get64(const std::string& in, size_t at) {
    return uint64_t(get32(in, at)) | uint64_t(get32(in, at + 4)) << 32;
}

const char SLOT_MAGIC[9] = "DBXSLOT1";
}  // namespace

/* A slot is the machine whole, or with ``base`` (any slot, itself a diff or
 * not: slots chain) only the 4 KiB pages that differ from the base's. */
void SaveState::saveMem(const std::string& name, const std::string& base) {
    if (name.empty()) throw Error("a memory slot needs a name");
    const Comps* b = nullptr;
    Comps holder;
    uint64_t base_fp = 0;
    if (!base.empty()) {
        if (base == name) throw Error("a slot cannot be its own base");
        if (mem_slots.find(base) == mem_slots.end())
            throw Error("no memory slot '" + base + "' to diff against");
        b = &full_comps(base, holder);
        base_fp = mem_slots[base].fp;
    }
    refuse_if_base(name);
    MemSlot slot;
    slot.base = base;
    for (CompEntry::iterator i = components.begin(); i != components.end(); ++i) {
        std::ostringstream ss(std::ios::out | std::ios::binary);
        i->second.comp.getBytes(ss);
        std::string full = ss.str();
        if (b) {
            auto bc = b->find(i->first);
            full = diff_encode(bc == b->end() ? std::string() : bc->second, full);
        }
        slot.bytes += full.size();
        slot.comps[i->first] = std::move(full);
    }
    slot.fp = slot_fingerprint(slot, base_fp);
    mem_slots[name] = std::move(slot);
}

void SaveState::loadMem(const std::string& name) const {
    Comps holder;
    const Comps& comps = full_comps(name, holder);
    for (CompEntry::const_iterator i = components.begin(); i != components.end(); ++i) {
        auto c = comps.find(i->first);
        if (c == comps.end()) throw Error("slot '" + name + "' lacks " + i->first);
        std::istringstream ss(c->second, std::ios::in | std::ios::binary);
        i->second.comp.setBytes(ss);
    }
}

/* Slot ``name`` as a file: its stored bytes (a diff when it has a base),
 * zlib-compressed, after the base's name and fingerprint -- another
 * emulator holding the same base reads it back (readMem).  Format, little
 * endian: "DBXSLOT1", u32 base name length, the name, u64 base fingerprint,
 * u64 fingerprint, u64 raw size, u64 compressed size, then zlib of: u32
 * components, each u32 name length, name, u64 size, bytes. */
std::string SaveState::encodeMem(const std::string& name) const {
    auto it = mem_slots.find(name);
    if (it == mem_slots.end()) throw Error("no memory slot '" + name + "'");
    const MemSlot& slot = it->second;
    uint64_t base_fp = 0;
    if (!slot.base.empty()) {
        auto bt = mem_slots.find(slot.base);
        if (bt == mem_slots.end()) throw Error("the base of '" + name + "' is gone");
        base_fp = bt->second.fp;
    }
    std::string raw;
    put32(raw, uint32_t(slot.comps.size()));
    for (const auto& c : slot.comps) {
        put32(raw, uint32_t(c.first.size()));
        raw += c.first;
        put64(raw, c.second.size());
        raw += c.second;
    }
    uLongf packed_size = compressBound(uLong(raw.size()));
    std::string packed(packed_size, '\0');
    if (compress2(reinterpret_cast<Bytef*>(&packed[0]), &packed_size,
                  reinterpret_cast<const Bytef*>(raw.data()), uLong(raw.size()), 1) != Z_OK)
        throw Error("compressing slot '" + name + "' failed");
    packed.resize(packed_size);
    std::string head(SLOT_MAGIC, 8);
    put32(head, uint32_t(slot.base.size()));
    head += slot.base;
    put64(head, base_fp);
    put64(head, slot.fp);
    put64(head, raw.size());
    put64(head, packed.size());
    return head + packed;
}

void SaveState::writeMem(const std::string& name, const std::string& file) const {
    const std::string data = encodeMem(name);
    std::string tmp = file + ".part";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) throw Error("cannot write " + tmp);
        out.write(data.data(), std::streamsize(data.size()));
        if (!out) throw Error("writing " + tmp + " failed");
    }
    if (std::rename(tmp.c_str(), file.c_str()) != 0) throw Error("cannot rename " + tmp);
}

/* A slot file (writeMem) as slot ``name``.  Its base is the file's (or
 * ``base``, when given), which must be here and -- with ``check`` --
 * fingerprint as the file's did: a diff applied to another base would be
 * another machine.  Without it the caller vouches for the base (two
 * emulators at the same guest state differ in host clocks and paths). */
void SaveState::readMem(const std::string& name, const std::string& file, const std::string& base,
                        bool check) {
    if (name.empty()) throw Error("a memory slot needs a name");
    std::ifstream in(file, std::ios::binary);
    if (!in) throw Error("cannot read " + file);
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    decodeMem(name, data, base, check, file);
}

/* A slot's bytes (encodeMem: what writeMem writes) as slot ``name``;
 * ``label`` names them in errors (a file, or "the data"). */
void SaveState::decodeMem(const std::string& name, const std::string& data, const std::string& base,
                          bool check, const std::string& label) {
    if (name.empty()) throw Error("a memory slot needs a name");
    if (data.size() < 12 || data.compare(0, 8, SLOT_MAGIC, 8) != 0)
        throw Error(label + " is not a memory slot");
    size_t at = 8;
    uint32_t base_len = get32(data, at);
    at += 4;
    if (at + base_len + 32 > data.size()) throw Error(label + " is truncated");
    std::string slot_base = data.substr(at, base_len);
    at += base_len;
    uint64_t base_fp = get64(data, at), fp = get64(data, at + 8);
    uint64_t raw_size = get64(data, at + 16), packed_size = get64(data, at + 24);
    at += 32;
    if (at + packed_size != data.size()) throw Error(label + " is truncated");
    MemSlot slot;
    slot.base = base.empty() ? slot_base : base;
    uint64_t have_fp = 0;
    if (!slot.base.empty()) {
        auto bt = mem_slots.find(slot.base);
        if (bt == mem_slots.end()) throw Error("no memory slot '" + slot.base + "' (the base of " + label + ")");
        have_fp = bt->second.fp;
        if (check && have_fp != base_fp)
            throw Error("slot '" + slot.base + "' is not the state " + label + " was saved against");
    } else if (base_len != 0) {
        throw Error(label + " needs its base '" + slot_base + "'");
    }
    if (slot.base == name) throw Error("a slot cannot be its own base");
    refuse_if_base(name);
    std::string raw(size_t(raw_size), '\0');
    uLongf raw_len = uLongf(raw_size);
    if (uncompress(reinterpret_cast<Bytef*>(&raw[0]), &raw_len,
                   reinterpret_cast<const Bytef*>(data.data() + at), uLong(packed_size)) != Z_OK
        || raw_len != raw_size)
        throw Error(label + ": its data does not decompress");
    size_t p = 0;
    if (raw.size() < 4) throw Error(label + ": no components");
    uint32_t count = get32(raw, p);
    p += 4;
    for (uint32_t k = 0; k < count; k++) {
        if (p + 4 > raw.size()) throw Error(label + ": a component is truncated");
        uint32_t nlen = get32(raw, p);
        p += 4;
        if (p + nlen + 8 > raw.size()) throw Error(label + ": a component is truncated");
        std::string cname = raw.substr(p, nlen);
        p += nlen;
        uint64_t size = get64(raw, p);
        p += 8;
        if (p + size > raw.size()) throw Error(label + ": a component is truncated");
        slot.bytes += size_t(size);
        slot.comps[cname] = raw.substr(p, size_t(size));
        p += size_t(size);
    }
    // the data as written (against the label's base fingerprint), then the
    // slot's own here (against this base's)
    if (slot_fingerprint(slot, base_fp) != fp)
        throw Error(label + ": its fingerprint does not match its data");
    slot.fp = slot_fingerprint(slot, have_fp);
    mem_slots[name] = std::move(slot);
}

void SaveState::dropMem(const std::string& name) {
    refuse_if_base(name);
    mem_slots.erase(name);
}

size_t SaveState::memBytes(const std::string& name) const {
    auto it = mem_slots.find(name);
    return it == mem_slots.end() ? 0 : it->second.bytes;
}

void SaveState::save(size_t slot) { //throw (Error)
	if (slot >= SLOT_COUNT*MAX_PAGE)  return;
#ifdef C_SDL2
        SDL_PauseAudioDevice(SDL2_AudioDevice, 0);
#else
        SDL_PauseAudio(0);
#endif
	bool save_err=false;
	if((MEM_TotalPages()*4096/1024/1024)>1024) {
		LOG_MSG("Stopped. 1 GB is the maximum memory size for saving/loading states.");
		notifyError("Unsupported memory size for saving states.", false);
		return;
	}
	bool compresssaveparts = static_cast<Section_prop *>(control->GetSection("dosbox"))->Get_bool("compresssaveparts");
	const char *save_remark = "";
#if !defined(HX_DOS)
	if (auto_save_state)
		save_remark = "Auto-save";
	else if (!noremark_save_state) {
		/* NTS: tinyfd_inputBox() returns a string from an internal statically declared char array.
		 *      It is not necessary to free the return string, but it is important to understand that
		 *      the next call to tinyfd_inputBox() will obliterate the previously returned string.
		 *      See src/libs/tinyfiledialogs/tinyfiledialogs.c line 5069 --J.C. */
		/* NTS: The code was originally written to declare save_remark as char* default assigned to string
		 *      constant "", but GCC (rightfully so) complains you're pointing char* at something that
		 *      is stored const by the compiler. "save_remark" is not modified past this point, so it
		 *      has been changed to const char* and the return value of tinyfd_inputBox() is given to
		 *      a local temporary char* string where the modification can be made, and *then* assigned
		 *      to the const char* string for the rest of this function. */
		bool fs=GFX_IsFullscreen();
		if (fs) GFX_SwitchFullScreen();
		MAPPER_ReleaseAllKeys();
		GFX_LosingFocus();
		GFX_ReleaseMouse();
		char *new_remark = tinyfd_inputBox("Save state", "Please enter remark for the state (optional; 30 characters maximum). Click the Cancel button to cancel the saving.", " ");
		MAPPER_ReleaseAllKeys();
		GFX_LosingFocus();
		if (fs&&!GFX_IsFullscreen()) GFX_SwitchFullScreen();
		if (new_remark==NULL) return;
		new_remark=trim(new_remark);
		if (strlen(new_remark)>30) new_remark[30]=0;
		save_remark = new_remark;
	}
#endif
	int errclose;
	std::string save;
	const bool to_memory = savestate_to_memory;
	if (to_memory) {
		save = "data";  // savestate_save_data: no file, no slot directory
	} else if (use_save_file && savefilename.size()) {
		/* A caller that names a file (QMP savestate, a script) needs no slot
		 * directory.  This used to create one anyway, leaving an empty
		 * `save/` in the program's own directory for every snapshot taken
		 * to a path the caller gave. */
		save = savefilename;
	} else {
		std::string path;
		bool Get_Custom_SaveDir(std::string& savedir);
		if(!Get_Custom_SaveDir(path)) {
			path = working_dir + CROSS_FILESPLIT + "save";
			Cross::CreateDir(path);
		}
		path += CROSS_FILESPLIT;
		std::stringstream slotname;
		slotname << slot+1;
		save = path + slotname.str() + ".sav";
	}
    LOG_MSG("Saving state to slot: %d (%s)", (int)slot + 1, save.c_str());

	zipFile zf;
	{
		const char *global_comment = "DOSBox-X save state";
		zlib_filefunc64_def ffunc;
		if (to_memory) {
			savestate_save_data.clear();
			ffunc.zopen64_file = memzip_open;
			ffunc.zread_file = memzip_read;
			ffunc.zwrite_file = memzip_write;
			ffunc.ztell64_file = memzip_tell;
			ffunc.zseek64_file = memzip_seek;
			ffunc.zclose_file = memzip_close;
			ffunc.zerror_file = memzip_error;
			ffunc.opaque = &savestate_save_data;
		} else {
#ifdef USEWIN32IOAPI
		fill_win32_filefunc64A(&ffunc);
#else
		fill_fopen64_filefunc(&ffunc);
#endif
		remove(save.c_str());
		}
		zf = zipOpen2_64(save.c_str(),APPEND_STATUS_CREATE,&global_comment,&ffunc);
	}
	if (zf == NULL) { save_err = true; goto done; }

	{
		zip_fileinfo zi; zipSetCurrentTime(zi);
		if ((errclose=zipOutOpenFile(zf,"DOSBox-X_Version",zi,compresssaveparts)) != ZIP_OK) { save_err = true; goto done; }
		zip_ostreambuf zos(zf); std::ostream emulatorversion(&zos);

		emulatorversion << "DOSBox-X " << VERSION << " (" << SDL_STRING << ")" << std::endl << GetPlatform(true) << std::endl << UPDATED_STR;
		/* 2025/01/12: Backwards compat: The old code compressed data to zlib, even though the ZIP support code
		 *             already applies compression. This is to tell the old code that we did not compress the
		 *             data (the ZIP support code did though). */
		emulatorversion << std::endl << "No compression";

		if ((errclose=zos.close()) != ZIP_OK) { save_err = true; goto done; }
	}
	{
		zip_fileinfo zi; zipSetCurrentTime(zi);
		if ((errclose=zipOutOpenFile(zf,"State_Format",zi,compresssaveparts)) != ZIP_OK) { save_err = true; goto done; }
		zip_ostreambuf zos(zf); std::ostream stateformat(&zos);

		stateformat << SAVESTATE_FORMAT;

		if ((errclose=zos.close()) != ZIP_OK) { save_err = true; goto done; }
	}
	{
		zip_fileinfo zi; zipSetCurrentTime(zi);
		if ((errclose=zipOutOpenFile(zf,"Program_Name",zi,compresssaveparts)) != ZIP_OK) { save_err = true; goto done; }
		zip_ostreambuf zos(zf); std::ostream programname(&zos);

		programname << RunningProgram;

		if ((errclose=zos.close()) != ZIP_OK) { save_err = true; goto done; }
	}
	{
		zip_fileinfo zi; zipSetCurrentTime(zi);
		if ((errclose=zipOutOpenFile(zf,"Memory_Size",zi,compresssaveparts)) != ZIP_OK) { save_err = true; goto done; }
		zip_ostreambuf zos(zf); std::ostream memorysize(&zos);

		memorysize << std::to_string( MEM_TotalPages());

		if ((errclose=zos.close()) != ZIP_OK) { save_err = true; goto done; }
	}
	{
		zip_fileinfo zi; zipSetCurrentTime(zi);
		if ((errclose=zipOutOpenFile(zf,"Machine_Type",zi,compresssaveparts)) != ZIP_OK) { save_err = true; goto done; }
		zip_ostreambuf zos(zf); std::ostream machinetype(&zos);

		machinetype << getType();

		if ((errclose=zos.close()) != ZIP_OK) { save_err = true; goto done; }
	}
	{
		zip_fileinfo zi; zipSetCurrentTime(zi);
		if ((errclose=zipOutOpenFile(zf,"Time_Stamp",zi,compresssaveparts)) != ZIP_OK) { save_err = true; goto done; }
		zip_ostreambuf zos(zf); std::ostream timestamp(&zos);

		timestamp << getTime(true);

		if ((errclose=zos.close()) != ZIP_OK) { save_err = true; goto done; }
	}
	{
		zip_fileinfo zi; zipSetCurrentTime(zi);
		if ((errclose=zipOutOpenFile(zf,"Save_Remark",zi,compresssaveparts)) != ZIP_OK) { save_err = true; goto done; }
		zip_ostreambuf zos(zf); std::ostream saveremark(&zos);

		saveremark << std::string(save_remark);

		if ((errclose=zos.close()) != ZIP_OK) { save_err = true; goto done; }
	}
	for (CompEntry::iterator i = components.begin(); i != components.end(); ++i) {
		zip_fileinfo zi; zipSetCurrentTime(zi);
		if ((errclose=zipOutOpenFile(zf,i->first.c_str(),zi,compresssaveparts)) != ZIP_OK) { save_err = true; goto done; }
		zip_ostreambuf zos(zf); std::ostream ss(&zos);

		i->second.comp.getBytes(ss);

		if ((errclose=zos.close()) != ZIP_OK) { save_err = true; goto done; }
	}

done:
	if (zf != NULL) {
		errclose = zipClose(zf,NULL);
		if (errclose != ZIP_OK) save_err = true;
	}

	if (!dos_kernel_disabled && !to_memory) flagged_backup((char *)save.c_str());

	if (save_err)
		notifyError(MSG_Get("SAVE_FAILED"));
	else
		LOG_MSG("[%s]: Saved. (Slot %d)", getTime().c_str(), (int)slot+1);
}

void savestatecorrupt(const char* part) {
	LOG_MSG("Save state corrupted! Program in inconsistent state! - %s", part);
	systemmessagebox("Error", MSG_Get("SAVE_CORRUPTED"),"ok","error", 1);
}

bool confres=false;
std::string loadstate_detail_saved;
std::string loadstate_detail_current;
bool loadstateconfirm(int ind) {
	if (ind<0||ind>4) return false;
	confres=true;
	GUI_Shortcut(23+ind);
	bool ret=confres;
	confres=false;
	return ret;
}

void SaveState::load(size_t slot) const { //throw (Error)
	//	if (isEmpty(slot)) return;
	bool load_err=false;
	std::string state_format_error;
	if((MEM_TotalPages()*4096/1024/1024)>1024) {
		LOG_MSG("Stopped. 1 GB is the maximum memory size for saving/loading states.");
		notifyError("Unsupported memory size for loading states.", false);
		return;
	}
#ifdef C_SDL2
        SDL_PauseAudioDevice(SDL2_AudioDevice, 0);
#else
        SDL_PauseAudio(0);
#endif
	std::string path;
	int err;
	bool Get_Custom_SaveDir(std::string& savedir);
	if(!Get_Custom_SaveDir(path)) {
        path = working_dir + CROSS_FILESPLIT + "save";
    }
    path += CROSS_FILESPLIT;

	std::string temp;
	temp = path;
	std::stringstream slotname;
	slotname << slot+1;
	std::string save=use_save_file&&savefilename.size()?savefilename:temp+slotname.str()+".sav";
	const bool from_memory = !savestate_load_data.empty();
	std::ifstream check_slot;
	if (!from_memory) check_slot.open(save.c_str(), std::ifstream::in);
	if(!from_memory && check_slot.fail()) {
		LOG_MSG("No saved slot - %d (%s)",(int)slot+1,save.c_str());
		notifyError(use_save_file&&savefilename.size()?"The selected save file is currently empty.":"The selected save slot is an empty slot.", false);
		load_err=true;
		return;
	}
	if (!from_memory) check_slot.close();
    LOG_MSG("Loading state from slot: %d (%s)", (int)slot + 1, from_memory ? "data" : save.c_str());

	unz_file_info64 file_info;
	unzFile zf;
	{
		zlib_filefunc64_def ffunc;
		if (from_memory) {
			ffunc.zopen64_file = memzip_open;
			ffunc.zread_file = memzip_read;
			ffunc.zwrite_file = memzip_write;
			ffunc.ztell64_file = memzip_tell;
			ffunc.zseek64_file = memzip_seek;
			ffunc.zclose_file = memzip_close;
			ffunc.zerror_file = memzip_error;
			ffunc.opaque = const_cast<std::string*>(&savestate_load_data);
		} else {
#ifdef USEWIN32IOAPI
		fill_win32_filefunc64A(&ffunc);
#else
		fill_fopen64_filefunc(&ffunc);
#endif
		}
		zf = unzOpen2_64(from_memory ? "data" : save.c_str(),&ffunc);
	}
	if (zf == NULL) { load_err=true; goto done; }

	{
		if ((err=unzLocateFile(zf,"DOSBox-X_Version",1/*case sensitive*/)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzOpenCurrentFile(zf)) != UNZ_OK) { load_err=true; goto done; }
		zip_istreambuf zis(zf);

		char buffer[4096];
		std::streamsize sz = zis.xsgetn((zip_istreambuf::char_type*)buffer,sizeof(buffer)-1); buffer[sz] = 0;

		char *p;
		if (strstr(buffer, "\nNo compression") != NULL) {
			/* 2025/01/12: Removal of this string is required to match version string below even if now ignored */
			p=strrchr(buffer, '\n');
			if (p!=NULL) *p=0;
		}
		p=strrchr(buffer, '\n'); /* Remove i.e. "Linux" */
		if (p!=NULL) *p=0;
		std::string emulatorversion = std::string("DOSBox-X ") + VERSION + std::string(" (") + SDL_STRING + std::string(")");
		if (strcasecmp(buffer,emulatorversion.c_str())) {
			loadstate_detail_saved = strlen(buffer) ? std::string(buffer) : std::string("(none)");
			loadstate_detail_current = emulatorversion;
			if(!force_load_state&&!loadstateconfirm(0)) {
				LOG_MSG("Aborted. Check your DOSBox-X version: %s",buffer);
				load_err=true;
				goto done;
			}
		}

		if ((err=zis.close()) != ZIP_OK) { load_err=true; goto done; }
	}

	{
		/* Refuse a state from another layout, even with force_load_state: the
		 * version string cannot tell a rebuild from the same release apart,
		 * and a mismatched component layout silently misreads every later
		 * component rather than failing. */
		if ((err=unzLocateFile(zf,"State_Format",1/*case sensitive*/)) != UNZ_OK) {
			state_format_error = "This savestate predates the state format in this DOSBox-X build; take it again.";
			LOG_MSG("Aborted. Savestate has no State_Format entry (older build).");
			load_err=true;
			goto done;
		}
		if ((err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzOpenCurrentFile(zf)) != UNZ_OK) { load_err=true; goto done; }
		zip_istreambuf zis(zf);

		char buffer[4096];
		std::streamsize size = zis.xsgetn((zip_istreambuf::char_type*)buffer,sizeof(buffer)-1); buffer[size] = 0;
		if (strcmp(buffer, SAVESTATE_FORMAT) != 0) {
			state_format_error = std::string("This savestate's state format (") + buffer +
				") does not match this build (" + SAVESTATE_FORMAT + "); take it again.";
			LOG_MSG("Aborted. Savestate state format %s, expected %s.", buffer, SAVESTATE_FORMAT);
			load_err=true;
			goto done;
		}

		if ((err=zis.close()) != ZIP_OK) { load_err=true; goto done; }
	}

	{
		if ((err=unzLocateFile(zf,"Program_Name",1/*case sensitive*/)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzOpenCurrentFile(zf)) != UNZ_OK) { load_err=true; goto done; }
		zip_istreambuf zis(zf);

		char buffer[4096];
		size_t length = (size_t)zis.xsgetn((zip_istreambuf::char_type*)buffer,sizeof(buffer)-1); buffer[length] = 0;

		if (!length||(size_t)length!=RunningProgram.size()||strncmp(buffer,RunningProgram.c_str(),length)) {
			buffer[length]='\0';
			loadstate_detail_saved = length ? std::string(buffer) : std::string("(none)");
			loadstate_detail_current = RunningProgram.empty() ? std::string("(none)") : RunningProgram;
			if(!force_load_state&&!loadstateconfirm(1)) {
				LOG_MSG("Aborted. Check your program name: %s",buffer);
				load_err=true;
				goto done;
			}
			if (length<9) {
				static char pname[9];
				if (length) {
					strncpy(pname,buffer,length);
					pname[length]=0;
				} else
					strcpy(pname, "DOSBOX-X");
				RunningProgram=pname;
				void GFX_SetTitle(int32_t cycles, int frameskip, Bits timing, bool paused);
				GFX_SetTitle(-1,-1,-1,false);
			}
		}

		if ((err=zis.close()) != ZIP_OK) { load_err=true; goto done; }
	}

	{
		if ((err=unzLocateFile(zf,"Memory_Size",1/*case sensitive*/)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzOpenCurrentFile(zf)) != UNZ_OK) { load_err=true; goto done; }
		zip_istreambuf zis(zf);

		char buffer[4096];
		size_t length = (size_t)zis.xsgetn((zip_istreambuf::char_type*)buffer,sizeof(buffer)-1); buffer[length] = 0;

		char str[10];
		itoa((int)MEM_TotalPages(), str, 10);
		if(!length||(size_t)length!=strlen(str)||strncmp(buffer,str,length)) {
			buffer[length]='\0';
			{
				char tmp[32];
				int saved_mb = length ? (atoi(buffer)*4096/1024/1024) : 0;
				int current_mb = (int)MEM_TotalPages()*4096/1024/1024;
				snprintf(tmp,sizeof(tmp),"%d MB",saved_mb);
				loadstate_detail_saved = tmp;
				snprintf(tmp,sizeof(tmp),"%d MB",current_mb);
				loadstate_detail_current = tmp;
			}
			if(!force_load_state&&!loadstateconfirm(2)) {
				int size=atoi(buffer)*4096/1024/1024;
				LOG_MSG("Aborted. Check your memory size: %d MB", size);
				load_err=true;
				goto done;
			}
		}

		if ((err=zis.close()) != ZIP_OK) { load_err=true; goto done; }
	}

	{
		if ((err=unzLocateFile(zf,"Machine_Type",1/*case sensitive*/)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzOpenCurrentFile(zf)) != UNZ_OK) { load_err=true; goto done; }
		zip_istreambuf zis(zf);

		char buffer[4096];
		size_t length = (size_t)zis.xsgetn((zip_istreambuf::char_type*)buffer,sizeof(buffer)-1); buffer[length] = 0;

		char str[20];
		strcpy(str, getType().c_str());
		if(!length||(size_t)length!=strlen(str)||strncmp(buffer,str,length)) {
			buffer[length]='\0';
			loadstate_detail_saved = length ? std::string(buffer) : std::string("(none)");
			loadstate_detail_current = std::string(str);
			if(!force_load_state&&!loadstateconfirm(3)) {
				LOG_MSG("Aborted. Check your machine type: %s",buffer);
				load_err=true;
				goto done;
			}
		}

		if ((err=zis.close()) != ZIP_OK) { load_err=true; goto done; }
	}

	for (CompEntry::const_iterator i = components.begin(); i != components.end(); ++i) {
		if ((err=unzLocateFile(zf,i->first.c_str(),1/*case sensitive*/)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) != UNZ_OK) { load_err=true; goto done; }
		if ((err=unzOpenCurrentFile(zf)) != UNZ_OK) { load_err=true; goto done; }
		zip_istreambuf zis(zf); std::istream ss(&zis);

		i->second.comp.setBytes(ss);

		if ((err=zis.close()) != ZIP_OK) { load_err=true; goto done; }
	}

done:
	if (zf != NULL) {
		err = unzClose(zf);
		if (err != UNZ_OK) load_err = true;
	}

	if (!dos_kernel_disabled) flagged_restore((char *)save.c_str());

	/* load_err was set all the way down this function and then read by
	 * nothing: the epilogue logged on success and stayed silent on failure,
	 * so a load that got nowhere was indistinguishable from one that
	 * worked. Over the wire that is the worst possible answer -- QMP
	 * loadstate returned {"return": {...}} for a file that is not a state
	 * at all, and anything that loads a state and then measures the guest
	 * blames whatever it was measuring. save() has always reported its
	 * failures here; load() now does the same.
	 *
	 * Interactively this is a visible change: a failed load now opens the
	 * same error dialog a failed save does, where before it did nothing.
	 * That is deliberate. A load that fails partway leaves the guest
	 * holding a mixture of old and new component state, which is exactly
	 * the condition a user must be told about rather than discover later.
	 * A remote-driven load takes the savestate_suppress_dialogs path in
	 * notifyError() instead, so the message goes back to the QMP client
	 * and no dialog is opened. */
	if (load_err)
		notifyError(state_format_error.empty() ? std::string(MSG_Get("LOAD_FAILED")) : state_format_error);
	else
		LOG_MSG("[%s]: Loaded. (Slot %d)", getTime().c_str(), (int)slot+1);
}

bool SaveState::isEmpty(size_t slot) const {
	if (slot >= SLOT_COUNT*MAX_PAGE) return true;
	std::string path;
	bool Get_Custom_SaveDir(std::string& savedir);
	if(Get_Custom_SaveDir(path)) {
		path+=CROSS_FILESPLIT;
	} else {
		extern std::string capturedir;
		const size_t last_slash_idx = capturedir.find_last_of("\\/");
		if (std::string::npos != last_slash_idx) {
			path = capturedir.substr(0, last_slash_idx);
		} else {
			path = ".";
		}
		path += CROSS_FILESPLIT;
		path +="save";
		path += CROSS_FILESPLIT;
	}
	std::string temp;
	temp = path;
	std::stringstream slotname;
	slotname << slot+1;
	std::string save=temp+slotname.str()+".sav";
	std::ifstream check_slot;
	check_slot.open(save.c_str(), std::ifstream::in);
	return check_slot.fail();
}

void SaveState::removeState(size_t slot) const {
	if (slot >= SLOT_COUNT*MAX_PAGE) return;
	std::string path;
	bool Get_Custom_SaveDir(std::string& savedir);
	if(Get_Custom_SaveDir(path)) {
		path+=CROSS_FILESPLIT;
	} else {
		extern std::string capturedir;
		const size_t last_slash_idx = capturedir.find_last_of("\\/");
		if (std::string::npos != last_slash_idx) {
			path = capturedir.substr(0, last_slash_idx);
		} else {
			path = ".";
		}
		path += CROSS_FILESPLIT;
		path +="save";
		path += CROSS_FILESPLIT;
	}
	std::string temp;
	temp = path;
	std::stringstream slotname;
	slotname << slot+1;
	std::string save=temp+slotname.str()+".sav";
	std::ifstream check_slot;
	check_slot.open(save.c_str(), std::ifstream::in);
	if(check_slot.fail()) {
		LOG_MSG("No saved slot - %d (%s)",(int)slot+1,save.c_str());
		notifyError("The selected save slot is an empty slot.", false);
		return;
	}
	if (loadstateconfirm(4)) {
		check_slot.close();
		remove(save.c_str());
		check_slot.open(save.c_str(), std::ifstream::in);
		if (!check_slot.fail()) notifyError("Failed to remove the state in the save slot.");
		if (page!=GetGameState()/SaveState::SLOT_COUNT)
			SetGameState((int)slot);
		else
			refresh_slots();
	}
}

std::string SaveState::getName(size_t slot, bool nl) const {
	if (slot >= SLOT_COUNT*MAX_PAGE) return "["+std::string(MSG_Get("EMPTY_SLOT"))+"]";
	std::string path;
	bool Get_Custom_SaveDir(std::string& savedir);
	if(Get_Custom_SaveDir(path)) {
		path+=CROSS_FILESPLIT;
	} else {
		extern std::string capturedir;
		const size_t last_slash_idx = capturedir.find_last_of("\\/");
		if (std::string::npos != last_slash_idx) {
			path = capturedir.substr(0, last_slash_idx);
		} else {
			path = ".";
		}
		path += CROSS_FILESPLIT;
		path +="save";
		path += CROSS_FILESPLIT;
	}
	std::string temp;
	temp = path;
	std::stringstream slotname;
	slotname << slot+1;
	std::string save=nl&&use_save_file&&savefilename.size()?savefilename:temp+slotname.str()+".sav";
	std::ifstream check_slot;
	check_slot.open(save.c_str(), std::ifstream::in);
	if (check_slot.fail()) return nl?"(Empty state)":"["+std::string(MSG_Get("EMPTY_SLOT"))+"]";
	check_slot.close();

	unzFile zf;
	{
		zlib_filefunc64_def ffunc;
#ifdef USEWIN32IOAPI
		fill_win32_filefunc64A(&ffunc);
#else
		fill_fopen64_filefunc(&ffunc);
#endif
		zf = unzOpen2_64(save.c_str(),&ffunc);
	}
	if (zf == NULL) return "(Error slot)";

	int err;
	std::string ret;
	char buffer1[4096];
	unz_file_info64 file_info;

	if (	(err=unzLocateFile(zf,"Program_Name",1/*case sensitive*/)) == UNZ_OK &&
		(err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) == UNZ_OK) {
		if ((err=unzOpenCurrentFile(zf)) == UNZ_OK) {
			zip_istreambuf zis(zf);
			size_t length = (size_t)zis.xsgetn((zip_istreambuf::char_type*)buffer1,sizeof(buffer1)-1); buffer1[length] = 0;
			zis.close();
			ret += nl?"Program: "+(!strlen(buffer1)?"-":std::string(buffer1))+"\n":"[Program: "+std::string(buffer1)+"]";
		}
	}

	if (	(err=unzLocateFile(zf,"Time_Stamp",1/*case sensitive*/)) == UNZ_OK &&
		(err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) == UNZ_OK) {
		if ((err=unzOpenCurrentFile(zf)) == UNZ_OK) {
			zip_istreambuf zis(zf);
			size_t length = (size_t)zis.xsgetn((zip_istreambuf::char_type*)buffer1,sizeof(buffer1)-1); buffer1[length] = 0;
			zis.close();
			ret += nl?"Timestamp: "+(!strlen(buffer1)?"-":std::string(buffer1))+"\n":" ("+std::string(buffer1)+")";
		}
	}

	if (	(err=unzLocateFile(zf,"Save_Remark",1/*case sensitive*/)) == UNZ_OK &&
		(err=unzGetCurrentFileInfo64(zf,&file_info,NULL,0,NULL,0,NULL,0)) == UNZ_OK) {
		if ((err=unzOpenCurrentFile(zf)) == UNZ_OK) {
			zip_istreambuf zis(zf);
			size_t length = (size_t)zis.xsgetn((zip_istreambuf::char_type*)buffer1,sizeof(buffer1)-1); buffer1[length] = 0;
			zis.close();
			if (length != 0) ret += nl?"Remark: "+(!strlen(buffer1)?"-":std::string(buffer1))+"\n":" - "+std::string(buffer1);
		}
	}
    unzClose(zf);
	return ret;
}
