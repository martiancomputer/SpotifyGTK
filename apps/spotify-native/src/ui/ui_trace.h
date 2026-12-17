#pragma once
#ifdef SPOTIFYGTK_VERBOSE
void spotifygtk_ui_trace_init (const char *main_log_path);
void spotifygtk_ui_trace_shutdown (void);
#else
static inline void spotifygtk_ui_trace_init (const char *path) { (void)path; }
static inline void spotifygtk_ui_trace_shutdown (void) {}
#endif
