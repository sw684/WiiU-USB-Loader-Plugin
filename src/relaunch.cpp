// Some games start themselves again with other arguments to switch modes: Call of Duty: Black Ops II and Ghosts for
// multiplayer and zombies, SteamWorld Collection for the game picked in its menu. The console then starts the title that
// is running, which is Daily Log, and that would be the real one. So the Stroopwafel plugin is told first: it serves the
// same game to that start too, and has the launch note for main.cpp again.
//
// The arguments go through it as well, not through the system: it puts them where cos.xml's normally are, after the
// program's name. That's where the games look: SteamWorld takes argv[1], and Black Ops II passes cos.xml's own again.
#include "relaunch_args.h"

#include <coreinit/debug.h>
#include <coreinit/ios.h>
#include <wups.h>

extern bool gUsbldrSaveRedirectActive; // freespace_hook.cpp: true while a USB game is set up

// Not on the stack: game threads can have small ones. No newlib here (see CLAUDE.md).
static struct {
    uint32_t command;
    char text[1024]; // USBLDR_ARGS_MAX in the Stroopwafel plugin's protocol.h
} sRequest __attribute__((aligned(0x40)));

DECL_FUNCTION(void, SYSRelaunchTitle, uint32_t argc, char **argv) {
    if (!gUsbldrSaveRedirectActive) return real_SYSRelaunchTitle(argc, argv);
    int res       = -1;
    uint32_t size = relaunchArgs(sRequest.text, sizeof sRequest.text, argc, argv);
    if (!size) { // without them it still starts again, in its normal mode
        sRequest.text[0] = 0;
        size             = 1;
        OSReport("[usbldr relaunch] the arguments are too long, left out\n");
    }
    int fd = IOS_Open("/dev/usbldr", (IOSOpenMode) 0);
    if (fd >= 0) {
        sRequest.command = 0xE6; // IPC_USBLDR_RELAUNCH
        res              = IOS_Ioctl(fd, 100, &sRequest, 4 + size, nullptr, 0);
        IOS_Close(fd);
    }
    OSReport("[usbldr relaunch] %u arguments: %s (%d)\n", (unsigned) argc, sRequest.text, res);
    if (res == 0) real_SYSRelaunchTitle(0, nullptr);
    else real_SYSRelaunchTitle(argc, argv);
}
WUPS_MUST_REPLACE_FOR_PROCESS(SYSRelaunchTitle, WUPS_LOADER_LIBRARY_SYSAPP, SYSRelaunchTitle, WUPS_FP_TARGET_PROCESS_GAME);
