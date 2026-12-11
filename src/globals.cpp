/**
 * @file globals.cpp
 * @brief Definitions for globally accessible variables and functions.
 */
// local includes
#include "globals.h"

safe::mail_t mail::man;
thread_pool_util::ThreadPool task_pool;
std::atomic<bool> display_cursor {true};  // NOSONAR(cpp:S6012): GCC 15 rejects CTAD after the explicit extern declaration.

#ifdef _WIN32
nvprefs::nvprefs_interface nvprefs_instance;
#endif
