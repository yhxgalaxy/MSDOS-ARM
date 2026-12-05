#ifndef V86_H
#define V86_H

void v86_init(void);
int  v86_run_file(const char *path, const char *args, int *exitcode);

#endif
