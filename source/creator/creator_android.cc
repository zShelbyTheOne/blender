/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup creator
 *
 * Android-specific creator entry point, used when Blender runs inside an APK.
 *
 * Blender is built as a shared library (libblender.so) which the
 * NativeActivity BlenderActivity loads at startup; android_main in
 * GHOST_AndroidMain.cc owns the frame loop and calls GHOST_android_launch
 * below once the window exists.
 */

#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include <android/log.h>
#include <unistd.h>


#include "creator_intern.h"

#define BLENDER_LOG_TAG "blender"

/* -------------------------------------------------------------------- */
/** \name Standard Output Redirection to the System Log
 * \{ */

static void stdio_logcat_pump_fn(int read_fd)
{
  char buffer[1024];
  ssize_t size;

  while ((size = read(read_fd, buffer, sizeof(buffer) - 1)) > 0) {
    buffer[size] = '\0';
    __android_log_write(ANDROID_LOG_INFO, BLENDER_LOG_TAG, buffer);
  }

  close(read_fd);
}

static bool redirect_stdio_to_logcat()
{
  int fds[2];
  if (pipe(fds) == -1) {
    return false;
  }

  setvbuf(stdout, nullptr, _IOLBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);
  dup2(fds[1], STDOUT_FILENO);
  dup2(fds[1], STDERR_FILENO);
  close(fds[1]);

  std::thread(stdio_logcat_pump_fn, fds[0]).detach();
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Entry Point
 * \{ */

/* Called by android_main (GHOST_AndroidMain.cc) on APP_CMD_INIT_WINDOW.
 * Runs Blender init via creator_main, which hands the context back through
 * GHOST_androidfinalize and returns; android_main then drives
 * WM_main_loop_body per frame. */
namespace blender {
int GHOST_android_launch(int argc, const char **argv)
{
  if (!redirect_stdio_to_logcat()) {
    __android_log_write(ANDROID_LOG_WARN,
                        BLENDER_LOG_TAG,
                        "creator: Failed to redirect stdio to Android system log.");
  }
  printf("creator: entering Blender main().\n");
  return ::creator_main(argc, argv);
}
}  // namespace blender

/** \} */
