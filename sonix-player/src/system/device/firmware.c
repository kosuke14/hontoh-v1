#include "firmware.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/audio/audio.h"
#include "src/system/audio/usbhostmode.h"
#include "src/system/audio/usbhostprobe.h"
#include "src/system/device/clock.h"
#include "src/system/device/led.h"
#include "src/system/core/config.h"
#include "src/system/streaming/qobuzcache.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/jellyfincache.h"
#include "src/system/streaming/soundcloudcache.h"
#include "src/system/streaming/tidalcache.h"
#include "src/system/remote/dlna.h"
#include "src/system/device/power.h"
#include "src/system/device/sysinfo.h"
#include "src/system/device/system.h"


// The card is scanned once and every name compared case-insensitively,
// rather than guessing at spellings: FAT is case-insensitive but exFAT and
// ext4 are not, and a file written by Windows can land as UPDATE.UPT while
// the stock player only ever looks for update.upt. One readdir covers them
// all -- and there is no cheaper way to be right about it.
static bool find_in_dir(const char *root, const char *stem, char *out, size_t out_size) {
	char wanted[80];
	snprintf(wanted, sizeof(wanted), "%s.upt", stem);

	DIR *dir = opendir(root);
	if (!dir) {
		return false;
	}

	bool found = false;
	struct dirent *de;
	while (!found && (de = readdir(dir)) != NULL) {
		if (strcasecmp(de->d_name, wanted) != 0) {
			continue;
		}
		snprintf(out, out_size, "%s/%s", root, de->d_name);

		struct stat st;
		if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) {
			found = true;
		}
	}

	closedir(dir);
	if (!found) {
		out[0] = '\0';
	}
	return found;
}

const char *firmware_update_stem(void) {
	// The file name THIS model owns is preferred: "v1.upt" on the V1. The
	// stock recovery also accepts the generic "update.upt" that TempoTec's
	// official downloads used, so that is the fallback in
	// firmware_update_file_find(); it is safe here because this build targets
	// only the V1 and the recovery image is the V1's own.
	//
	const char *name = config_get("firmware", "name", "");
	if (name && *name) {
		return name;
	}
	const sysinfo_model_t *model = sysinfo_model();
	if (!model) {
		fprintf(stderr, "firmware: device-name in system-info.json names no player this build knows"
						" ('%s'); no update file will be looked for\n",
				sysinfo_device_name());
		return NULL;
	}
	return model->update_stem;
}

bool firmware_update_file_find(char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	out[0] = '\0';

	const char *root = storage_sd_root();
	if (!root || !*root) {
		return false;
	}

	const char *name = firmware_update_stem();
	if (name && *name && find_in_dir(root, name, out, out_size)) {
		return true;
	}
	// TempoTec's stock package and recovery both accept update.upt (the stock
	// player tries it first). Keep accepting it as a fallback so a card
	// prepared the old way reaches the recovery screen too.
	return find_in_dir(root, "update", out, out_size);
}

#ifndef HOST_BUILD
static bool recovery_marker_present(void) {
	// nanddump is in /usr/sbin on the V1. Its output is the marker followed by
	// spaces/NULs, so match the string rather than the whole block.
	FILE *p = popen("/usr/sbin/nanddump -q -a -s 0 -l 32 /dev/mtd5 2>/dev/null", "r");
	if (!p) {
		return false;
	}
	char buf[256];
	size_t got = fread(buf, 1, sizeof(buf) - 1, p);
	pclose(p);
	buf[got] = '\0';
	return strstr(buf, "ota:kernel2") != NULL;
}

static bool arm_recovery_marker(void) {
	// PATH is explicit: system() runs through a non-interactive shell that may
	// not have sourced /etc/profile, and bootmode.sh calls flash_erase and
	// nandwrite by bare name from /usr/sbin. Without this, a missing /usr/sbin
	// silently left the device rebooting back into the normal system.
	int rc = system("PATH=/bin:/sbin:/usr/bin:/usr/sbin /usr/bin/bootmode.sh Recovery");
	bool can_read_back = access("/usr/sbin/nanddump", X_OK) == 0;
	if (rc == 0 && (!can_read_back || recovery_marker_present())) {
		return true;
	}
	if (rc != 0) {
		printf("firmware: bootmode.sh Recovery failed (rc=%d)\n", rc);
	} else {
		printf("firmware: recovery marker did not read back; rewriting\n");
	}
	printf("firmware: retrying recovery marker write directly\n");
	rc = system("PATH=/bin:/sbin:/usr/bin:/usr/sbin /usr/sbin/flash_erase /dev/mtd5 0 1 && "
				"printf '%-256s' 'ota:kernel2' | /usr/sbin/nandwrite -s 0 -p /dev/mtd5 -");
	if (rc != 0) {
		printf("firmware: direct recovery marker write failed (rc=%d)\n", rc);
		return false;
	}
	if (can_read_back && !recovery_marker_present()) {
		printf("firmware: recovery marker still missing after direct write\n");
		return false;
	}
	return true;
}
#endif

bool firmware_update_start(void) {
#ifdef HOST_BUILD
	printf("firmware: (host build) would arm recovery and reboot\n");
	return false;
#else
	// Recovery or another firmware may not know how to clear our host
	// override. Never hand control to it while restoration is outstanding, and
	// clear the setting: it describes a port the new firmware will not know it
	// inherited.
	if (!usbhostmode_release(true)) {
		fprintf(stderr, "firmware: USB role could not be restored; update refused\n");
		return false;
	}
	printf("firmware: arming recovery\n");

	// Playback down first: the card is about to be handed to the recovery
	// kernel, and the decoder still has it open.
	audio_stop();

	// The streaming caches (tracks and covers) survive no power cycle, the
	// update's included.
	qobuzcache_clear_on_exit();
	tidalcache_clear_on_exit();
	soundcloudcache_clear_on_exit();
	jellyfincache_clear_on_exit();
	podcastcache_clear_on_exit();
	dlna_clear_on_exit();

	// The clock goes into the RTC on the way out, like every other exit path
	// -- recovery reboots the device a second time when it is done, and the
	// time would otherwise be whatever the RTC last knew.
	clock_shutdown();

	// Write the boot selector before touching the screen, so a failure can
	// still be shown on the open page instead of rebooting into the normal
	// system with no update screen.
	sync();
	if (!arm_recovery_marker()) {
		return false;
	}

	// The screen fades out the way the power key puts it out, first: what
	// follows holds this thread for seconds, and a frozen page reads as a
	// device that has hung. A dark one reads as a device that is restarting.
	power_screen_off();
	// And the status LED with it, faded out like every other exit path -- without
	// this it stayed lit through the whole recovery reboot.
	led_shutdown();

	// The recovery kernel reads the update off the card: it finds it clean.
	storage_release_for_shutdown();
	sync();
	sleep(1);

	int rc = system("PATH=/bin:/sbin:/usr/bin:/usr/sbin reboot");
	(void)rc;

	// Spins here rather than returning, as the stock binary does: with recovery
	// already armed there is nothing sensible left to do, and going back to the
	// settings page would leave the device one power-cycle away from an update
	// the user is no longer expecting.
	sleep(10);
	reboot(RB_AUTOBOOT);
	for (;;) {
		sleep(1);
	}
	return true;
#endif
}
