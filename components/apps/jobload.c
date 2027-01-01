/* jobload.c -- submit com.darwin.corenfc to the running launchd with liblaunch's launch_msg(). */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct _launch_data *launch_data_t;
typedef enum {
	LAUNCH_DATA_DICTIONARY = 1, LAUNCH_DATA_ARRAY, LAUNCH_DATA_FD, LAUNCH_DATA_INTEGER, LAUNCH_DATA_REAL,
	LAUNCH_DATA_BOOL, LAUNCH_DATA_STRING, LAUNCH_DATA_OPAQUE, LAUNCH_DATA_ERRNO, LAUNCH_DATA_MACHPORT,
} launch_data_type_t;
extern launch_data_t launch_data_alloc(launch_data_type_t);
extern launch_data_type_t launch_data_get_type(const launch_data_t);
extern void launch_data_free(launch_data_t);
extern void launch_data_dict_insert(launch_data_t, const launch_data_t, const char *);
extern void launch_data_array_set_index(launch_data_t, const launch_data_t, size_t);
extern launch_data_t launch_data_new_string(const char *);
extern launch_data_t launch_data_new_bool(bool);
extern long long launch_data_get_integer(const launch_data_t);
extern int launch_data_get_errno(const launch_data_t);
extern launch_data_t launch_msg(const launch_data_t);

int
main(void)
{
	launch_data_t msg = launch_data_alloc(LAUNCH_DATA_DICTIONARY);
	launch_data_t job = launch_data_alloc(LAUNCH_DATA_DICTIONARY);
	launch_data_t args = launch_data_alloc(LAUNCH_DATA_ARRAY);
	launch_data_t services = launch_data_alloc(LAUNCH_DATA_DICTIONARY);
	launch_data_t resp;

	printf("jobload: euid %d, submitting com.darwin.corenfc\n", geteuid());
	launch_data_dict_insert(job, launch_data_new_string("com.darwin.corenfc"), "Label");
	launch_data_array_set_index(args, launch_data_new_string("/darwin/bin/corenfc_server"), 0);
	launch_data_dict_insert(job, args, "ProgramArguments");
	launch_data_dict_insert(services, launch_data_new_bool(true), "com.apple.nfcd.service.corenfc");
	launch_data_dict_insert(job, services, "MachServices");
	launch_data_dict_insert(job, launch_data_new_string("mobile"), "UserName");
	launch_data_dict_insert(job, launch_data_new_string("Interactive"), "ProcessType");
	launch_data_dict_insert(job, launch_data_new_string("/dev/console"), "StandardErrorPath");
	launch_data_dict_insert(msg, job, "SubmitJob");
	resp = launch_msg(msg);
	launch_data_free(msg);
	if (resp == NULL) {
		printf("jobload: launch_msg: %s\n", strerror(errno));
		return 1;
	}
	if (launch_data_get_type(resp) == LAUNCH_DATA_ERRNO) {
		int e = launch_data_get_errno(resp);
		printf("jobload: launchd answered errno %d (%s)\n", e, e ? strerror(e) : "OK");
		launch_data_free(resp);
		return e != 0;
	}
	/* array answer (job_import_bulk) or anything else */
	printf("jobload: launchd answered type %d\n", (int)launch_data_get_type(resp));
	launch_data_free(resp);
	return 0;
}
