#include "register_types.h"

#include "core/object/class_db.h"
#include "video_streamer.h"

void initialize_video_streamer_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE) {
		return;
	}
	ClassDB::register_class<VideoStreamer>();
}

void uninitialize_video_streamer_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE) {
		return;
	}
}
