#pragma once

class JobSource;

void  flowcontrol_init(void);
Error flowcontrol(uint32_t o_label, const char* line, size_t& pos, bool& skip);

// Remove every loop/conditional frame belonging to a job source that is about
// to be destroyed.  Frames hold raw JobSource pointers for position restore.
void flowcontrol_forget_source(JobSource* source);
