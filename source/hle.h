/**
 * @file hle.h
 * @brief Canonical storage path constants for PS Vita high-level emulation.
 */
#pragma once

// All of these come from CMakeLists.txt (per-port settings); the fallbacks only keep editors happy.
#ifndef DATA_PATH
#define DATA_PATH "ux0:data/ios_port/"
#endif
#ifndef GAME_APP
#define GAME_APP "Game.app"
#endif
#ifndef GAME_EXECUTABLE
#define GAME_EXECUTABLE "Game"
#endif
#ifndef GAME_BUNDLE_ID
#define GAME_BUNDLE_ID "com.example.game"
#endif
#ifndef GAME_VERSION
#define GAME_VERSION "1.0"
#endif
#ifndef GAME_NAME
#define GAME_NAME "Game"
#endif
#ifndef GAME_APP_DELEGATE
#define GAME_APP_DELEGATE "AppDelegate"
#endif
#ifndef GAME_GL_VIEW
#define GAME_GL_VIEW "EAGLView"
#endif

#define BUNDLE_PATH DATA_PATH GAME_APP "/"
#define DOCS_PATH   DATA_PATH "saves/"
#define LOGS_PATH   DATA_PATH "logs/"
