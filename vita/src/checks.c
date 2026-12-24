/* checks.c -- what the player has to have on the card, told on the screen when it is not there
 *
 * The dialog is the usual one of the Vita's ports: vitaGL up, the system's own message over it.
 */

#include <psp2/ctrl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/message_dialog.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vitaGL.h>

extern void vita_log_sync(void);

static int is_there(const char *path) {
	SceIoStat st;
	return sceIoGetstat(path, &st) >= 0;
}

__attribute__((noreturn)) void fatal_error(const char *fmt, ...) {
	static char text[512];
	va_list list;
	va_start(list, fmt);
	vsnprintf(text, sizeof(text), fmt, list);
	va_end(list);
	fprintf(stderr, "[FATAL] %s\n", text);
	vita_log_sync();

	vglInit(0);
	SceMsgDialogUserMessageParam message;
	memset(&message, 0, sizeof(message));
	message.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
	message.msg = (const SceChar8 *)text;
	SceMsgDialogParam param;
	sceMsgDialogParamInit(&param);
	param.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
	param.userMsgParam = &message;
	if (sceMsgDialogInit(&param) >= 0) {
		while (sceMsgDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED)
			vglSwapBuffers(GL_TRUE);
		sceMsgDialogTerm();
	}
	sceKernelExitProcess(0);
	while (1);
}

// Before anything else starts. The code in here was translated from one executable, the European disc's: with another one's
// data under it nothing would be where it is looked for
void check_files(const char *dir, const void *xbe, size_t size) {
	char path[128];
	uint32_t stamp = 0;
	if (!xbe)
		fatal_error("default.xbe is missing.\n\nCopy the files of your own FIFA Street disc (Xbox, Europe) to %s/", dir);
	if (size >= 0x118)
		memcpy(&stamp, (const uint8_t *)xbe + 0x114, sizeof(stamp));	// the image's date
	if (size != 2985984 || stamp != 1106269052)
		fatal_error("This default.xbe is not the one of FIFA Street for Xbox, European version.\n\nOther regions do not work with this port.");
	snprintf(path, sizeof(path), "%s/data/stadium", dir);
	if (!is_there(path))
		fatal_error("The game's data folder is missing.\n\nCopy the whole \"data\" folder of your disc to %s/", dir);
	if (!is_there("ur0:data/libshacccg.suprx") && !is_there("ur0:data/external/libshacccg.suprx"))
		fatal_error("libshacccg.suprx is not installed.\n\nInstall it with ShaRKBR33D and open the game again.");
}
