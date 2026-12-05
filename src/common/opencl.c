/*
    This file is part of darktable,
    Copyright (C) 2010-2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifdef HAVE_OPENCL

#include "common/opencl.h"
#include "common/bilateralcl.h"
#include "common/bilinear.h"
#include "common/color_picker.h"
#include "common/darktable.h"
#include "common/dlopencl.h"
#include "common/dwt.h"
#include "common/file_location.h"
#include "common/gaussian.h"
#include "common/guided_filter.h"
#include "common/heal.h"
#include "common/dng_opcode.h"
#include "common/histogram.h"
#include "common/interpolation.h"
#include "common/locallaplaciancl.h"
#include "common/opencl_drivers_blacklist.h"
#include "common/tea.h"
#include "control/conf.h"
#include "control/control.h"
#include "develop/blend.h"
#include "develop/pixelpipe.h"

#include <assert.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include <ctype.h>
#include <errno.h>
#include <libgen.h>
#include <sys/stat.h>
#include <zlib.h>

static const char *_opencl_get_vendor_by_id(unsigned int id);

static void _opencl_memory_statistics(int devid, const cl_mem mem, const dt_opencl_memory_t action);
static gboolean _opencl_load_program(const int dev,
                                     const int prog,
                                     const char *programname,
                                     const char *filename,
                                     const char *binname,
                                     const char *cachedir,
                                     char *md5sum,
                                     char **includemd5,
                                     gboolean *loaded_cached);

static gboolean _opencl_build_program(const int dev,
                                      const int prog,
                                      const char *binname,
                                      const char *cachedir,
                                      char *md5sum,
                                      const gboolean loaded_cached);

static char *_ascii_str_canonical(const char *in, char *out, int maxlen);

static char *_strsep(char **stringp, const char *delim);

/** read scheduling profile for config variables */
static dt_opencl_scheduling_profile_t _opencl_get_scheduling_profile(void);

/** adjust opencl subsystem according to scheduling profile */
static void _opencl_apply_scheduling_profile(dt_opencl_scheduling_profile_t profile);

static cl_event *_opencl_events_get_slot(const int devid, const char *tag);

static void _opencl_md5sum(const char **files, char **md5sums);

const char *cl_errstr(cl_int error)
{
  switch(error)
  {
    case CL_SUCCESS:
      return "CL_SUCCESS";
    case CL_DEVICE_NOT_FOUND:
      return "CL_DEVICE_NOT_FOUND";
    case CL_DEVICE_NOT_AVAILABLE:
      return "CL_DEVICE_NOT_AVAILABLE";
    case CL_COMPILER_NOT_AVAILABLE:
      return "CL_COMPILER_NOT_AVAILABLE";
    case CL_MEM_OBJECT_ALLOCATION_FAILURE:
      return "CL_MEM_OBJECT_ALLOCATION_FAILURE";
    case CL_OUT_OF_RESOURCES:
      return "CL_OUT_OF_RESOURCES";
    case CL_OUT_OF_HOST_MEMORY:
      return "CL_OUT_OF_HOST_MEMORY";
    case CL_PROFILING_INFO_NOT_AVAILABLE:
      return "CL_PROFILING_INFO_NOT_AVAILABLE";
    case CL_MEM_COPY_OVERLAP:
      return "CL_MEM_COPY_OVERLAP";
    case CL_IMAGE_FORMAT_MISMATCH:
      return "CL_IMAGE_FORMAT_MISMATCH";
    case CL_IMAGE_FORMAT_NOT_SUPPORTED:
      return "CL_IMAGE_FORMAT_NOT_SUPPORTED";
    case CL_BUILD_PROGRAM_FAILURE:
      return "CL_BUILD_PROGRAM_FAILURE";
    case CL_MAP_FAILURE:
      return "CL_MAP_FAILURE";
    case CL_MISALIGNED_SUB_BUFFER_OFFSET:
      return "CL_MISALIGNED_SUB_BUFFER_OFFSET";
    case CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST:
      return "CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST";
    case CL_COMPILE_PROGRAM_FAILURE:
      return "CL_COMPILE_PROGRAM_FAILURE";
    case CL_LINKER_NOT_AVAILABLE:
      return "CL_LINKER_NOT_AVAILABLE";
    case CL_LINK_PROGRAM_FAILURE:
      return "CL_LINK_PROGRAM_FAILURE";
    case CL_DEVICE_PARTITION_FAILED:
      return "CL_DEVICE_PARTITION_FAILED";
    case CL_KERNEL_ARG_INFO_NOT_AVAILABLE:
      return "CL_KERNEL_ARG_INFO_NOT_AVAILABLE";
    case CL_INVALID_VALUE:
      return "CL_INVALID_VALUE";
    case CL_INVALID_DEVICE_TYPE:
      return "CL_INVALID_DEVICE_TYPE";
    case CL_INVALID_PLATFORM:
      return "CL_INVALID_PLATFORM";
    case CL_INVALID_DEVICE:
      return "CL_INVALID_DEVICE";
    case CL_INVALID_CONTEXT:
      return "CL_INVALID_CONTEXT";
    case CL_INVALID_QUEUE_PROPERTIES:
      return "CL_INVALID_QUEUE_PROPERTIES";
    case CL_INVALID_COMMAND_QUEUE:
      return "CL_INVALID_COMMAND_QUEUE";
    case CL_INVALID_HOST_PTR:
      return "CL_INVALID_HOST_PTR";
    case CL_INVALID_MEM_OBJECT:
      return "CL_INVALID_MEM_OBJECT";
    case CL_INVALID_IMAGE_FORMAT_DESCRIPTOR:
      return "CL_INVALID_IMAGE_FORMAT_DESCRIPTOR";
    case CL_INVALID_IMAGE_SIZE:
      return "CL_INVALID_IMAGE_SIZE";
    case CL_INVALID_SAMPLER:
      return "CL_INVALID_SAMPLER";
    case CL_INVALID_BINARY:
      return "CL_INVALID_BINARY";
    case CL_INVALID_BUILD_OPTIONS:
      return "CL_INVALID_BUILD_OPTIONS";
    case CL_INVALID_PROGRAM:
      return "CL_INVALID_PROGRAM";
    case CL_INVALID_PROGRAM_EXECUTABLE:
      return "CL_INVALID_PROGRAM_EXECUTABLE";
    case CL_INVALID_KERNEL_NAME:
      return "CL_INVALID_KERNEL_NAME";
    case CL_INVALID_KERNEL_DEFINITION:
      return "CL_INVALID_KERNEL_DEFINITION";
    case CL_INVALID_KERNEL:
      return "CL_INVALID_KERNEL";
    case CL_INVALID_ARG_INDEX:
      return "CL_INVALID_ARG_INDEX";
    case CL_INVALID_ARG_VALUE:
      return "CL_INVALID_ARG_VALUE";
    case CL_INVALID_ARG_SIZE:
      return "CL_INVALID_ARG_SIZE";
    case CL_INVALID_KERNEL_ARGS:
      return "CL_INVALID_KERNEL_ARGS";
    case CL_INVALID_WORK_DIMENSION:
      return "CL_INVALID_WORK_DIMENSION";
    case CL_INVALID_WORK_GROUP_SIZE:
      return"CL_INVALID_WORK_GROUP_SIZE";
    case CL_INVALID_WORK_ITEM_SIZE:
      return"CL_INVALID_WORK_ITEM_SIZE";
    case CL_INVALID_GLOBAL_OFFSET:
      return"CL_INVALID_GLOBAL_OFFSET";
    case CL_INVALID_EVENT_WAIT_LIST:
      return"CL_INVALID_EVENT_WAIT_LIST";
    case CL_INVALID_EVENT:
      return"CL_INVALID_EVENT";
    case CL_INVALID_OPERATION:
      return"CL_INVALID_OPERATION";
    case CL_INVALID_GL_OBJECT:
      return"CL_INVALID_GL_OBJECT";
    case CL_INVALID_BUFFER_SIZE:
      return"CL_INVALID_BUFFER_SIZE";
    case CL_INVALID_MIP_LEVEL:
      return"CL_INVALID_MIP_LEVEL";
    case CL_INVALID_GLOBAL_WORK_SIZE:
      return"CL_INVALID_GLOBAL_WORK_SIZE";
    case CL_INVALID_PROPERTY:
      return"CL_INVALID_PROPERTY";
    case CL_INVALID_IMAGE_DESCRIPTOR:
      return"CL_INVALID_IMAGE_DESCRIPTOR";
    case CL_INVALID_COMPILER_OPTIONS:
      return"CL_INVALID_COMPILER_OPTIONS";
    case CL_INVALID_LINKER_OPTIONS:
      return"CL_INVALID_LINKER_OPTIONS";
    case CL_INVALID_DEVICE_PARTITION_COUNT:
      return"CL_INVALID_DEVICE_PARTITION_COUNT";
    case DT_OPENCL_DEFAULT_ERROR:
      return "DT_OPENCL_DEFAULT_ERROR";
    case DT_OPENCL_SYSMEM_ALLOCATION:
      return "DT_OPENCL_SYSMEM_ALLOCATION";
    case DT_OPENCL_PROCESS_CL:
      return "DT_OPENCL_PROCESS_CL";
    case DT_OPENCL_NODEVICE:
      return "DT_OPENCL_NODEVICE";
    case DT_OPENCL_SPURIOUS:
      return "DT_OPENCL_SPURIOUS";
    case DT_OPENCL_MIGRATE:
      return "DT_OPENCL_MIGRATE";
    default:
      return "Unknown OpenCL error";
  }
}

static inline gboolean _cl_running(void)
{
  const dt_opencl_t *cl = darktable.opencl;
  return cl->inited && cl->enabled && !cl->stopped;
}

static inline gboolean _cldev_running(const int devid)
{
  const dt_opencl_t *cl = darktable.opencl;
  return cl->inited && cl->enabled && !cl->stopped && (devid>=0);
}

static inline cl_int _migrate_cl_mem(const int devid, cl_mem mem, const dt_opencl_t *cl)
{
  const cl_mem list[1] = { mem };
  return (cl->dlocl->symbols->dt_clEnqueueMigrateMemObjects)
    (darktable.opencl->dev[devid].cmd_queue,
      1, list, CL_MIGRATE_MEM_OBJECT_CONTENT_UNDEFINED,
      0, NULL, NULL);
}

static cl_int _opencl_get_device_info(dt_opencl_t *cl,
                                      cl_device_id device,
                                      cl_device_info param_name,
                                      void **param_value,
                                      size_t *param_value_size)
{
  *param_value_size = SIZE_MAX;

  // 1. figure out how much memory is needed
  cl_int err = (cl->dlocl->symbols->dt_clGetDeviceInfo)
    (device, param_name, 0, NULL, param_value_size);
  if(err != CL_SUCCESS)
  {
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_get_device_info] could not query the actual size"
             " in bytes of info %d: %s", param_name, cl_errstr(err));
    goto error;
  }

  // 2. did we /actually/ get the size?
  if(*param_value_size == SIZE_MAX
     || *param_value_size == 0)
  {
    // both of these sizes make no sense. either i failed to parse
    // spec, or opencl implementation bug?
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_get_device_info] ERROR: no size returned,"
             " or zero size returned for data %d: %zu",
             param_name, *param_value_size);
    err = CL_INVALID_VALUE; // FIXME: anything better?
    goto error;
  }

  // 3. make sure that *param_value points to big-enough memory block
  {
    void *ptr = realloc(*param_value, *param_value_size);
    if(!ptr)
    {
      dt_print(DT_DEBUG_OPENCL,
               "[dt_opencl_get_device_info] memory allocation failed!"
               " tried to allocate %zu bytes for data %d: %s",
               *param_value_size, param_name, cl_errstr(err));
      err = CL_OUT_OF_HOST_MEMORY;
      goto error;
    }

    // allocation succeeded, update pointer.
    *param_value = ptr;
  }

  // 4. actually get the value
  err = (cl->dlocl->symbols->dt_clGetDeviceInfo)
    (device, param_name, *param_value_size, *param_value, NULL);
  if(err != CL_SUCCESS)
  {
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_get_device_info] could not query info %d: %s",
             param_name, cl_errstr(err));
    goto error;
  }

  return CL_SUCCESS;

error:
  free(*param_value);
  *param_value = NULL;
  *param_value_size = 0;
  return err;
}

gboolean dt_opencl_avoid_atomics(const int devid)
{
  const dt_opencl_t *cl = darktable.opencl;
  return (!_cldev_running(devid))
    ? FALSE
    : (cl->dev[devid].extensions & DT_OPENCL_ATOMIC_INT32) == DT_OPENCL_EXTENSION_NONE;
}

gboolean dt_opencl_unified_memory(const int devid)
{
  const dt_opencl_t *cl = darktable.opencl;
  return (!_cldev_running(devid)) ? FALSE : cl->dev[devid].unified_memory;
}

/* this defines an additional alignment requirement for opencl image width.
   It can have strong effects on processing speed. Reasonable values are a
   power of 2. set to 1 for no effect.
   FIXME we can possibly fix this per device
*/
unsigned int dt_opencl_tiling_align(const int devid)
{
  return 4;
}

static void _opencl_found_free(gpointer data)
{
  dt_opencl_found_t *found = data;
  g_free(found->cname);
  g_free(found->name);
  free(found);
}

static void _opencl_write_device_config(const int devid)
{
  if(devid <= DT_DEVICE_CPU) return;

  dt_opencl_t *cl = darktable.opencl;

// use threadsafe locale as we want to read/write floats safely
#if defined(WIN32)
  char *locale = strdup(setlocale(LC_ALL, NULL));
  _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
  setlocale(LC_NUMERIC, "C");
#else
  locale_t nlocale = newlocale(LC_NUMERIC_MASK, "C", (locale_t) 0);
  locale_t locale = uselocale(nlocale);
#endif

  gchar key[256] = { 0 };
  gchar dat[512] = { 0 };
  g_snprintf(key, sizeof(key), "%s%s", DT_CLDEVICE_HEAD, cl->dev[devid].cname);
  g_snprintf(dat, sizeof(dat), "events:%s asyncmode:%s device:%s unifraction: %.3f",
    cl->dev[devid].use_events ? "on" : "off",
    cl->dev[devid].asyncmode ? "on" : "off",
    cl->dev[devid].disabled ? "off" : "on",
    cl->dev[devid].unified_fraction);
  dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
           "[opencl_write_device_config] writing data '%s' for '%s'\n", dat, key);
  dt_conf_set_string(key, dat);

  // Write per device list of modules that should not use OpenCL
  g_snprintf(key, sizeof(key), "%s%s_nocl", DT_CLDEVICE_HEAD, cl->dev[devid].cname);
  g_snprintf(dat, sizeof(dat), "%s", cl->dev[devid].avoid ? cl->dev[devid].avoid : "");
  dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
           "[opencl_write_device_config] writing data '%s' for '%s'\n", dat, key);
  dt_conf_set_string(key, dat);

  // Take care of headroom, this is defined per device and the driver's device position to support systems
  // with two similar cards. Unlike devid, the position does not change when dt_opencl_init() renumbers the devices
  g_snprintf(key, sizeof(key), "%s%s_id%i", DT_CLDEVICE_HEAD, cl->dev[devid].cname, cl->dev[devid].driver_id);
  g_snprintf(dat, sizeof(dat), "headroom: %i", cl->dev[devid].headroom);
  dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
           "[opencl_write_device_config] writing data '%s' for '%s'\n", dat, key);
  dt_conf_set_string(key, dat);

#if defined(WIN32)
  if(locale)
  {
    setlocale(LC_ALL, locale);
    free(locale);
  }
  _configthreadlocale(_DISABLE_PER_THREAD_LOCALE);
#else
  uselocale(locale);
  freelocale(nlocale);
#endif
}

static gboolean _opencl_read_device_config(const int devid)
{
  if(devid <= DT_DEVICE_CPU) return FALSE;

// use threadsafe locale as we want to read/write floats safely
#if defined(WIN32)
  char *locale = strdup(setlocale(LC_ALL, NULL));
  _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
  setlocale(LC_NUMERIC, "C");
#else
  locale_t nlocale = newlocale(LC_NUMERIC_MASK, "C", (locale_t) 0);
  locale_t locale = uselocale(nlocale);
#endif

  dt_opencl_t *cl = darktable.opencl;
  dt_opencl_device_t *cldid = &cl->dev[devid];
  gchar key[256] = { 0 };
  g_snprintf(key, sizeof(key), "%s%s", DT_CLDEVICE_HEAD, cl->dev[devid].cname);

  const gboolean existing_device = dt_conf_key_not_empty(key);
  gboolean safety_ok = TRUE;
  if(existing_device)
  {
    const gchar *dat = dt_conf_get_string_const(key);
    char dummy[100];
    char events[100];
    char asyncmode[100];
    char disabled[100];
    float unified_fraction;
    sscanf(dat, "%s %s %s %s %f",
           events, asyncmode, disabled, dummy, &unified_fraction);

    cldid->use_events = g_strcmp0(events, "events:on") == 0;
    cldid->asyncmode = g_strcmp0(asyncmode, "asyncmode:on") == 0;
    cldid->disabled = g_strcmp0(disabled, "device:off") == 0;
    cldid->unified_fraction = unified_fraction;
  }

  // do some safety housekeeping
  if((cldid->unified_fraction < 0.02f) || (cldid->unified_fraction > 0.5f))
    cldid->unified_fraction = 0.25f;

  // Read the per-device list of modules to be avoided for OpenCL
  g_snprintf(key, sizeof(key), "%s%s_nocl", DT_CLDEVICE_HEAD, cl->dev[devid].cname);
  cldid->avoid = dt_conf_key_not_empty(key) ? dt_conf_get_string(key) : NULL;

  // Take care of headroom
  g_snprintf(key, sizeof(key), "%s%s_id%i", DT_CLDEVICE_HEAD, cldid->cname, cldid->driver_id);
  if(dt_conf_key_not_empty(key))
  {
    const gchar *dat = dt_conf_get_string_const(key);
    char dummy[100];
    int headroom;
    sscanf(dat, "%s %i", dummy, &headroom);
    if(headroom > 0) cldid->headroom = headroom;
  }
  else
    cldid->headroom = DT_OPENCL_DEFAULT_HEADROOM;

#if defined(WIN32)
  if(locale)
  {
    setlocale(LC_ALL, locale);
    free(locale);
  }
  _configthreadlocale(_DISABLE_PER_THREAD_LOCALE);
#else
  uselocale(locale);
  freelocale(nlocale);
#endif

  _opencl_write_device_config(devid);

  return !existing_device || !safety_ok;
}

// sort key for the device numbering in dt_opencl_init()
static int _opencl_device_rank(dt_opencl_t *cl,
                               const cl_device_id devid)
{
  cl_device_type type = 0;
  cl_bool unified_memory = CL_FALSE;
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_TYPE,
                                           sizeof(cl_device_type), &type, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_HOST_UNIFIED_MEMORY,
                                           sizeof(cl_bool), &unified_memory, NULL);
  if(type & CL_DEVICE_TYPE_CPU) return 2;
  return unified_memory ? 1 : 0;
}

// returns 0 if all ok or an error if we failed to init this device
static gboolean _opencl_device_init(dt_opencl_t *cl,
                                    const int dev,
                                    cl_device_id *devices,
                                    const int k)
{
  gboolean res = FALSE;
  cl_int err;

  memset(cl->dev[dev].program, 0x0, sizeof(cl_program) * DT_OPENCL_MAX_PROGRAMS);
  memset(cl->dev[dev].program_used, 0x0, sizeof(int) * DT_OPENCL_MAX_PROGRAMS);
  memset(cl->dev[dev].kernel, 0x0, sizeof(cl_kernel) * DT_OPENCL_MAX_KERNELS);
  memset(cl->dev[dev].kernel_used, 0x0, sizeof(int) * DT_OPENCL_MAX_KERNELS);
  cl->dev[dev].eventlist = NULL;
  cl->dev[dev].eventtags = NULL;
  cl->dev[dev].numevents = 0;
  cl->dev[dev].eventsconsolidated = 0;
  cl->dev[dev].maxevents = 0;
  cl->dev[dev].maxeventslot = 0;
  cl->dev[dev].lostevents = 0;
  cl->dev[dev].totalevents = 0;
  cl->dev[dev].totalsuccess = 0;
  cl->dev[dev].totallost = 0;
  cl->dev[dev].summary = CL_COMPLETE;
  cl->dev[dev].used_global_mem = 0;
  cl->dev[dev].max_mem_constant = 0;
  cl->dev[dev].compute_units = 0;
  cl->dev[dev].workgroup_size = 0;
  cl->dev[dev].local_size = 0;
  cl->dev[dev].workgroup_size_rec = 32; // default for OpenCL 1.2
  cl->dev[dev].cuda = FALSE;
  cl->dev[dev].fullname = NULL;
  cl->dev[dev].platform = NULL;
  cl->dev[dev].device_version = NULL;
  cl->dev[dev].cname = NULL;
  cl->dev[dev].options = NULL;
  cl->dev[dev].cflags = NULL;
  cl->dev[dev].avoid = NULL;
  cl->dev[dev].memory_in_use = 0;
  cl->dev[dev].peak_memory = 0;
  cl->dev[dev].used_available = 0;
  // setting sane/conservative defaults at first
  cl->dev[dev].unified_fraction = 0.25f;
  cl->dev[dev].unified_memory = FALSE;
  cl->dev[dev].clroundup_wd = 16;
  cl->dev[dev].clroundup_ht = 16;
  cl->dev[dev].use_events = TRUE;
  cl->dev[dev].asyncmode = FALSE;
  cl->dev[dev].disabled = FALSE;
  cl->dev[dev].headroom = 0;
  cl->dev[dev].vendor_id = 0;
  cl->dev[dev].tunehead = FALSE;
  cl->dev[dev].extensions = DT_OPENCL_EXTENSION_NONE;
  cl_device_id devid = cl->dev[dev].devid = devices[k];

  char *device_name = NULL;
  size_t device_name_size;

  char *device_name_cleaned = NULL;

  char *fullname = NULL;

  char *cname = NULL;
  char *pname = NULL;

  char *vendor = NULL;
  size_t vendor_size;

  char *driverversion = NULL;
  size_t driverversion_size;

  char *deviceversion = NULL;
  size_t deviceversion_size;

  size_t *infointtab = NULL;
  cl_device_type type;
  cl_device_fp_config fp_config;
  cl_bool image_support = 0;
  cl_bool device_available = 0;
  cl_uint vendor_id = 0;
  cl_bool little_endian = 0;
  cl_platform_id platform_id = 0;
  cl_bool unified_memory = 0;
  char *dtcache = calloc(PATH_MAX, sizeof(char));
  char *cachedir = calloc(PATH_MAX, sizeof(char));
  char *alnum_fullname = calloc(DT_OPENCL_CBUFFSIZE, sizeof(char));
  char *drvversion = calloc(DT_OPENCL_CBUFFSIZE, sizeof(char));
  char *platform_display_name = calloc(DT_OPENCL_CBUFFSIZE, sizeof(char));
  char *platform_name = calloc(DT_OPENCL_CBUFFSIZE, sizeof(char));
  char *platform_vendor = calloc(DT_OPENCL_CBUFFSIZE, sizeof(char));

  char kerneldir[PATH_MAX] = { 0 };
  char *filename = calloc(PATH_MAX, sizeof(char));
  char *confentry = calloc(PATH_MAX, sizeof(char));
  char *binname = calloc(PATH_MAX, sizeof(char));

  cl->dev[dev].busy = FALSE;

  // test GPU availability, vendor, memory, image support etc:
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_AVAILABLE,
                                           sizeof(cl_bool), &device_available, NULL);

  err = _opencl_get_device_info(cl, devid, CL_DEVICE_VENDOR,
                                  (void **)&vendor, &vendor_size);
  if(err != CL_SUCCESS)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "*** could not get vendor name of device %d: %s\n", k, cl_errstr(err));
    res = TRUE;
    goto end;
  }

  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_VENDOR_ID,
                                           sizeof(cl_uint), &vendor_id, NULL);

  err = _opencl_get_device_info(cl, devid, CL_DEVICE_NAME,
                                  (void **)&device_name, &device_name_size);
  if(err != CL_SUCCESS)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "*** could not get device name of device %d: %s\n",
                 k, cl_errstr(err));
    res = TRUE;
    goto end;
  }

  gboolean has_platform_name = TRUE;

  err = (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_PLATFORM,
                                                 sizeof(cl_platform_id), &platform_id, NULL);
  if(err != CL_SUCCESS)
  {
    has_platform_name = FALSE;
    g_strlcpy(platform_vendor, "no platform id", DT_OPENCL_CBUFFSIZE);
    g_strlcpy(platform_display_name, "no platform id", DT_OPENCL_CBUFFSIZE);
    dt_print_nts(DT_DEBUG_OPENCL,
                 "*** could not get platform id for device `%s' : %s\n",
                 device_name, cl_errstr(err));
  }
  else
  {
    err = (cl->dlocl->symbols->dt_clGetPlatformInfo)
      (platform_id, CL_PLATFORM_NAME, DT_OPENCL_CBUFFSIZE, platform_name, NULL);
    if(err != CL_SUCCESS)
    {
      has_platform_name = FALSE;
      g_strlcpy(platform_display_name, "???", DT_OPENCL_CBUFFSIZE);
      dt_print_nts(DT_DEBUG_OPENCL,
                   "*** could not get platform name for device `%s' : %s\n",
                   device_name, cl_errstr(err));
    }

    err = (cl->dlocl->symbols->dt_clGetPlatformInfo)
      (platform_id, CL_PLATFORM_VENDOR, DT_OPENCL_CBUFFSIZE, platform_vendor, NULL);
    if(err != CL_SUCCESS)
    {
      dt_print_nts(DT_DEBUG_OPENCL,
                   "*** could not get platform vendor for device `%s' : %s\n",
                   device_name, cl_errstr(err));
      g_strlcpy(platform_vendor, "???", DT_OPENCL_CBUFFSIZE);
    }
  }

  if(has_platform_name)
    g_strlcpy(platform_display_name, platform_name, DT_OPENCL_CBUFFSIZE);
  else
    g_strlcpy(platform_name, "unknownplatform", DT_OPENCL_CBUFFSIZE);


  gboolean is_mesa = FALSE;
  device_name_cleaned = strdup(device_name);
  // If platform_vendor starts with Mesa (matches also Mesa/X.org) remove
  // everything starting with the first open parenthesis and removes trailing
  // white spaces.
  if(!strncasecmp(platform_vendor, "Mesa", 4))
  {
    device_name_cleaned = g_strchomp(_strsep(&device_name_cleaned, "("));
    is_mesa = TRUE;
  }

  // get the fullname
  fullname = g_strdup_printf("%s %s", platform_name, device_name_cleaned);

  // get the canonical fullname
  cname = _ascii_str_canonical(fullname, NULL , 0);
  pname = _ascii_str_canonical(platform_name, NULL , 0);
  // take every detected platform and device into account of checksum
  cl->crc = crc32(cl->crc, (const unsigned char *)platform_name, strlen(platform_name));
  cl->crc = crc32(cl->crc, (const unsigned char *)device_name, strlen(device_name));

  cl->dev[dev].platform = strdup(platform_name);
  cl->dev[dev].fullname = strdup(fullname);
  cl->dev[dev].cname = strdup(cname);
  cl->dev[dev].vendor_id = vendor_id;

  const gboolean newdevice = _opencl_read_device_config(dev);
  dt_print_nts(DT_DEBUG_OPENCL,
               "\n   DEVICE:                   %d: '%s'%s\n",
               k, device_name, (newdevice) ? ", NEW" : "" );
  dt_print_nts(DT_DEBUG_OPENCL,
               "   CONF KEY:                 %s%s\n",
               DT_CLDEVICE_HEAD, cl->dev[dev].cname);
  dt_print_nts(DT_DEBUG_OPENCL,
               "   PLATFORM, VENDOR & ID:    %s, %s%s, ID=%d\n",
               cl->dev[dev].platform, is_mesa ? "Mesa:" : "", platform_vendor, vendor_id);
  dt_print_nts(DT_DEBUG_OPENCL,
               "   CANONICAL NAME:           %s\n", cl->dev[dev].cname);

  err = _opencl_get_device_info(cl, devid, CL_DRIVER_VERSION,
                                  (void **)&driverversion, &driverversion_size);
  if(err != CL_SUCCESS)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** driver version not available *** %s\n", cl_errstr(err));
    res = TRUE;
    cl->dev[dev].disabled |= TRUE;
    goto end;
  }

  err = _opencl_get_device_info(cl, devid, CL_DEVICE_VERSION,
                                  (void **)&deviceversion, &deviceversion_size);
  if(err != CL_SUCCESS)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** device version not available *** %s\n", cl_errstr(err));
    res = TRUE;
    cl->dev[dev].disabled |= TRUE;
    goto end;
  }
  cl->dev[dev].device_version = strdup(deviceversion);


  char *deviceextensions = NULL;
  size_t deviceextensions_size;
  err = _opencl_get_device_info(cl, devid, CL_DEVICE_EXTENSIONS,
                                  (void **)&deviceextensions, &deviceextensions_size);
  if(err == CL_SUCCESS && deviceextensions_size > 0)
  {
    if(strstr(deviceextensions, "cl_khr_global_int32_extended_atomics"))
      cl->dev[dev].extensions |= DT_OPENCL_ATOMIC_INT32;
    if(strstr(deviceextensions, "cl_khr_int64_base_atomics"))
      cl->dev[dev].extensions |= DT_OPENCL_ATOMIC_INT64;
    if(strstr(deviceextensions, "cl_ext_float_atomics"))
      cl->dev[dev].extensions |= DT_OPENCL_ATOMIC_FLOAT32;
    if(strstr(deviceextensions, "cl_khr_fp64"))
      cl->dev[dev].extensions |= DT_OPENCL_FLOAT64;

  }

  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_TYPE,
                                           sizeof(cl_device_type), &type, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_IMAGE_SUPPORT,
                                           sizeof(cl_bool), &image_support, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_IMAGE2D_MAX_HEIGHT,
                                           sizeof(size_t), &cl->dev[dev].max_image_height, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_IMAGE2D_MAX_WIDTH,
                                           sizeof(size_t), &cl->dev[dev].max_image_width, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_MAX_MEM_ALLOC_SIZE,
                                           sizeof(cl_ulong), &cl->dev[dev].max_mem_alloc, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_ENDIAN_LITTLE,
                                           sizeof(cl_bool), &little_endian, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_MAX_CONSTANT_BUFFER_SIZE,
                                           sizeof(cl_ulong), &cl->dev[dev].max_mem_constant, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_MAX_COMPUTE_UNITS,
                                           sizeof(cl_uint), &cl->dev[dev].compute_units, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_MAX_WORK_GROUP_SIZE,
                                           sizeof(size_t), &cl->dev[dev].workgroup_size, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_LOCAL_MEM_SIZE,
                                           sizeof(size_t), &cl->dev[dev].local_size, NULL);
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_SINGLE_FP_CONFIG,
                                           sizeof(cl_device_fp_config), &fp_config, NULL);
  if(fp_config & CL_FP_FMA)
    cl->dev[dev].extensions |= DT_OPENCL_FMA;
  if(fp_config & CL_FP_CORRECTLY_ROUNDED_DIVIDE_SQRT)
    cl->dev[dev].extensions |= DT_OPENCL_EXACT;

#if CL_TARGET_OPENCL_VERSION >= 300
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_PREFERRED_WORK_GROUP_SIZE_MULTIPLE,
                                           sizeof(size_t), &cl->dev[dev].workgroup_size_rec, NULL);
#endif

  // FIXME This test is deprecated for post 1.2 versions so if we do some cl version bump
  // we would want to use CL_DEVICE_SVM_CAPABILITIES instead
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_HOST_UNIFIED_MEMORY,
                                           sizeof(cl_bool), &unified_memory, NULL);
  cl->dev[dev].unified_memory = unified_memory ? TRUE : FALSE;

#ifndef _opencl_apply_scheduling_profile  // they never supported inline assembling
  if(strstr(platform_display_name, "NVIDIA CUDA"))
    cl->dev[dev].cuda = TRUE;
#endif

  const gboolean is_custom_device = type & CL_DEVICE_TYPE_CUSTOM;

  dt_print_nts(DT_DEBUG_OPENCL, "   DRIVER VERSION:           %s\n", driverversion);
  dt_print_nts(DT_DEBUG_OPENCL, "   DEVICE VERSION:           %s API=%s\n",
    cl->dev[dev].device_version,
    cl->api30 ? "300" : "120");
  dt_print_nts(DT_DEBUG_OPENCL, "   DEVICE_TYPE:              %s%s%s%s%s\n",
      ((type & CL_DEVICE_TYPE_CPU) == CL_DEVICE_TYPE_CPU) ? "CPU" : "",
      ((type & CL_DEVICE_TYPE_GPU) == CL_DEVICE_TYPE_GPU) ? "GPU" : "",
      ((type & CL_DEVICE_TYPE_CUSTOM) == CL_DEVICE_TYPE_CUSTOM) ? "CUSTOM" : "",
      (type & CL_DEVICE_TYPE_ACCELERATOR)                 ? ", Accelerator" : "",
      unified_memory ? ", unified mem" : ", dedicated mem" );

  if(is_custom_device && newdevice)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** discarding new custom device ***\n");
    cl->dev[dev].disabled |= TRUE;
    res = TRUE;
    goto end;
  }

  // PoCL is the only platform allowed to run OpenCL on the CPU: macOS'
  // CPU device fails to allocate images and its exports came out wrong
  if((type & CL_DEVICE_TYPE_CPU) && strcmp(pname, "portablecomputinglanguage"))
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** discarding CPU device, only PoCL may run on the CPU ***\n");
    res = TRUE;
    goto end;
  }

  if(strlen(deviceversion) < 9)
  {
     dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** no proper device version ***\n");
    res = TRUE;
    goto end;
  }
  else
  {
    if((strncmp(deviceversion+7, "1.0", 3) == 0)
      || (strncmp(deviceversion+7, "1.1", 3) == 0))
    {
      dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** insufficient device version ***\n");
      res = TRUE;
      goto end;
    }
  }

  if(!device_available)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** device is not available ***\n");
    res = TRUE;
    goto end;
  }

  if(!image_support)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** The OpenCL driver doesn't provide image support."
                 " See also 'clinfo' output ***\n");
    res = TRUE;
    cl->dev[dev].disabled |= TRUE;
    goto end;
  }

  if(!little_endian)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** device is not little endian ***\n");
    res = TRUE;
    cl->dev[dev].disabled |= TRUE;
    goto end;
  }

  (cl->dlocl->symbols->dt_clGetDeviceInfo)
    (devid, CL_DEVICE_GLOBAL_MEM_SIZE, sizeof(cl_ulong),
     &(cl->dev[dev].max_global_mem), NULL);
  if(cl->dev[dev].max_global_mem < (uint64_t)800ul * DT_MEGA)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** insufficient global memory %zu MB) ***\n",
                 (size_t)cl->dev[dev].max_global_mem / DT_MEGA);
    res = TRUE;
    cl->dev[dev].disabled |= TRUE;
    goto end;
  }

  const gboolean is_blacklisted = _opencl_check_driver_blacklist(deviceversion);

  // disable device for now if this is the first time detected and blacklisted too.
  if(newdevice && is_blacklisted)
  {
    // To keep installations we look for the old blacklist conf key
    const gboolean old_blacklist = dt_conf_get_bool("opencl_disable_drivers_blacklist");
    cl->dev[dev].disabled |= (old_blacklist) ? FALSE : TRUE;
    if(cl->dev[dev].disabled)
      dt_print_nts(DT_DEBUG_OPENCL, "   *** new device is blacklisted ***\n");
    res = TRUE;
    goto end;
  }

  dt_print_nts(DT_DEBUG_OPENCL,
               "   GLOBAL MEM SIZE:          %zu MB\n", (size_t)(cl->dev[dev].max_global_mem / DT_MEGA));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   MAX IMAGE ALLOC:          %zu MB\n", (size_t)(cl->dev[dev].max_mem_alloc / DT_MEGA));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   MAX IMAGE SIZE:           %zu x %zu\n", cl->dev[dev].max_image_width, cl->dev[dev].max_image_height);
  dt_print_nts(DT_DEBUG_OPENCL,
               "   MAX CONSTANT BUFFER:      %zu KB\n", (size_t)(cl->dev[dev].max_mem_constant / 1024));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   LOCAL MEM SIZE:           %zu KB\n", (size_t)(cl->dev[dev].local_size / 1024));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   COMPUTE UNITS:            %d\n", cl->dev[dev].compute_units);
  dt_print_nts(DT_DEBUG_OPENCL,
               "   MAX WORK GROUP SIZE:      %zu (%zu)\n",
               cl->dev[dev].workgroup_size, cl->dev[dev].workgroup_size_rec);

  cl_uint max_item_dimension = 0;
  (cl->dlocl->symbols->dt_clGetDeviceInfo)(devid, CL_DEVICE_MAX_WORK_ITEM_DIMENSIONS,
                                           sizeof(max_item_dimension), &max_item_dimension, NULL);
  dt_print_nts(DT_DEBUG_OPENCL,
               "   MAX WORK ITEM DIMENSIONS: %d [ ", max_item_dimension);

  size_t infointtab_size;
  err = _opencl_get_device_info(cl, devid, CL_DEVICE_MAX_WORK_ITEM_SIZES,
                                  (void **)&infointtab, &infointtab_size);
  if(err == CL_SUCCESS)
  {
    for(size_t i = 0; i < max_item_dimension; i++)
      dt_print_nts(DT_DEBUG_OPENCL, "%zu ", infointtab[i]);
    free(infointtab);
    infointtab = NULL;
    dt_print_nts(DT_DEBUG_OPENCL, "]\n");
  }
  else
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** could not get maximum work item sizes ***\n");
    res = TRUE;
    cl->dev[dev].disabled |= TRUE;
    goto end;
  }

  dt_print_nts(DT_DEBUG_OPENCL,
               "   ASYNC PIXELPIPE:          %s\n", STR_YESNO(cl->dev[dev].asyncmode));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   SUPPORTED ATOMICS:        %s%s%s\n",
               cl->dev[dev].extensions & DT_OPENCL_ATOMIC_INT32 ? "INT32 " : "",
               cl->dev[dev].extensions & DT_OPENCL_ATOMIC_INT64 ? "INT64 " : "",
               cl->dev[dev].extensions & DT_OPENCL_ATOMIC_FLOAT32 ? "FLOAT32 " : "");
  dt_print_nts(DT_DEBUG_OPENCL,
               "   SUPPORTED DOUBLE:         %s\n",
               STR_YESNO(cl->dev[dev].extensions & DT_OPENCL_FLOAT64));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   FLOAT32 FMA:              %s\n",
               STR_YESNO(cl->dev[dev].extensions & DT_OPENCL_FMA));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   EXACT FLOAT32 DIV&SQRT:   %s\n",
               STR_YESNO(cl->dev[dev].extensions & DT_OPENCL_EXACT));

  /* The roundup data for width&height are mainly relevant for kernels called without locals
     as good values improve performance.
     Profiling this is simply not worth the effort, we can do a very good guess based on
     maximum workgroup size for the device.
     Tests to do this per kernel via dt_opencl_get_kernel_work_group_size() shows that the
     overhead decreases performance for those simple kernels so we go the easy way.
  */
  if(cl->dev[dev].workgroup_size >= 1024)
  {
    cl->dev[dev].clroundup_wd = 32;
    cl->dev[dev].clroundup_ht = 32;
  }
  else if(cl->dev[dev].workgroup_size >= 512)
  {
    cl->dev[dev].clroundup_wd = 32;
    cl->dev[dev].clroundup_ht = 16;
  }
  else
  {
    cl->dev[dev].clroundup_wd = 16;
    cl->dev[dev].clroundup_ht = 16;
  }

  dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
               "   ROUNDUP WIDTH & HEIGHT    %ix%i\n", cl->dev[dev].clroundup_wd, cl->dev[dev].clroundup_ht);
  dt_print_nts(DT_DEBUG_OPENCL,
               "   EVENTS HANDLED:           %s\n", STR_YESNO(cl->dev[dev].use_events));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   OPENCL FAST MODE:         %s\n", STR_YESNO(cl->fastcl));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   DEFAULT DEVICE:           %s\n", STR_YESNO(type & CL_DEVICE_TYPE_DEFAULT));
  dt_print_nts(DT_DEBUG_OPENCL,
               "   AVOIDED MODULES:          %s\n", cl->dev[dev].avoid ? cl->dev[dev].avoid : "none");

  if(cl->dev[dev].disabled)
  {
    dt_print_nts(DT_DEBUG_OPENCL, "   *** marked as disabled ***\n");
    res = TRUE;
    goto end;
  }

  cl->dev[dev].context = (cl->dlocl->symbols->dt_clCreateContext)
    (0, 1, &devid, NULL, NULL, &err);
  if(err != CL_SUCCESS)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** could not create context *** %s\n", cl_errstr(err));
    res = TRUE;
    goto end;
  }
  // create a command queue for first device the context reported
  cl->dev[dev].cmd_queue = (cl->dlocl->symbols->dt_clCreateCommandQueue)(
      cl->dev[dev].context, devid,
      (darktable.unmuted & DT_DEBUG_PERF)
      ? CL_QUEUE_PROFILING_ENABLE
      : 0,
      &err);
  if(err != CL_SUCCESS)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** could not create command queue *** %s\n", cl_errstr(err));
    res = TRUE;
    goto end;
  }

  dt_loc_get_user_cache_dir(dtcache, PATH_MAX * sizeof(char));

  int len = MIN(strlen(fullname),1024 * sizeof(char));
  int j = 0;
  // remove non-alphanumeric chars from device name
  for(int i = 0; i < len; i++)
    if(isalnum(fullname[i])) alnum_fullname[j++] = fullname[i];
  alnum_fullname[j] = 0;

  len = MIN(strlen(driverversion), 1024 * sizeof(char));
  j = 0;
  // remove non-alphanumeric chars from driver version
  for(int i = 0; i < len; i++)
    if(isalnum(driverversion[i])) drvversion[j++] = driverversion[i];
  drvversion[j] = 0;
  snprintf(cachedir, PATH_MAX * sizeof(char),
           "%s" G_DIR_SEPARATOR_S "cached_v%d_%skernels_for_%s_%s",
    dtcache, DT_OPENCL_KERNELS,
    cl->fastcl ? "fast" : "std",
    alnum_fullname, drvversion);
  if(g_mkdir_with_parents(cachedir, 0700) == -1)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   *** failed to create kernel directory `%s' ***\n", cachedir);
    res = TRUE;
    goto end;
  }

  dt_loc_get_kerneldir(kerneldir, sizeof(kerneldir));
  dt_print_nts(DT_DEBUG_OPENCL, "   KERNEL BUILD DIRECTORY:   %s\n", kerneldir);
  dt_print_nts(DT_DEBUG_OPENCL, "   KERNEL DIRECTORY:         %s\n", cachedir);

  snprintf(filename, PATH_MAX * sizeof(char),
           "%s" G_DIR_SEPARATOR_S "programs.conf", kerneldir);

  char *escapedkerneldir = NULL;
#if !defined(__APPLE__) && !(defined(__linux__) && defined(__aarch64__))
  escapedkerneldir = g_strdup_printf("\"%s\"", kerneldir);
#else
  escapedkerneldir = dt_util_str_replace(kerneldir, " ", "\\ ");
#endif

  const char* compile_opt = cl->fastcl ? DT_OPENCL_DEFAULT_COMPILE_OPTI : DT_OPENCL_DEFAULT_COMPILE_DEFAULT;
  cl->dev[dev].cflags = g_strdup_printf("-w %s%s -D%s=1 -DDT_OPENCL_FAST=%d",
                                compile_opt,
                                cl->dev[dev].cuda && cl->dev[dev].extensions ? " -DNVIDIA_SM_20=1" : "",
                                _opencl_get_vendor_by_id(vendor_id),
                                cl->fastcl ? 1 : 0);
  cl->dev[dev].options = g_strdup_printf("%s -I%s",
                             cl->dev[dev].cflags, escapedkerneldir);

  dt_print_nts(DT_DEBUG_OPENCL, "   CL COMPILER COMMAND:      %s\n", cl->dev[dev].options);
  g_free(escapedkerneldir);
  escapedkerneldir = NULL;

  const char *clincludes[DT_OPENCL_MAX_INCLUDES] = { "rgb_norms.h",
                                                     "noise_generator.h",
                                                     "color_conversion.h",
                                                     "colorspaces.cl",
                                                     "colorspace.h",
                                                     "common.h",
                                                     "guided_filter.cl",
                                                     "grain.h",
                                                     "bilinear.h",
                                                     "lut3d.h",
                                                     "hdr_transfer.h" };

  char *includemd5[DT_OPENCL_MAX_INCLUDES] = { NULL };
  _opencl_md5sum(clincludes, includemd5);

  if(newdevice)
  {
    _opencl_write_device_config(dev);
  }

  // now load all darktable cl kernels.
  // TODO: compile as a job?
  double tstart = dt_get_debug_wtime();
  FILE *f = g_fopen(filename, "rb");
  if(f)
  {
    while(!feof(f))
    {
      int prog = -1;
      gchar *confline_pattern =
        g_strdup_printf("%%%zu[^\n]\n", PATH_MAX * sizeof(char) - 1);
      int rd = fscanf(f, confline_pattern, confentry);
      g_free(confline_pattern);
      if(rd != 1) continue;
      // remove comments:
      size_t end = strlen(confentry);
      for(size_t pos = 0; pos < end; pos++)
        if(confentry[pos] == '#')
        {
          confentry[pos] = '\0';
          for(int l = pos - 1; l >= 0; l--)
          {
            if(confentry[l] == ' ')
              confentry[l] = '\0';
            else
              break;
          }
          break;
        }
      if(confentry[0] == '\0') continue;

      const char *programname = NULL, *programnumber = NULL;
      gchar **tokens = g_strsplit_set(confentry, " \t", 2);
      if(tokens)
      {
        programname = tokens[0];
        if(tokens[0])
          programnumber = tokens[1]; // if the 0st wasn't NULL then we
                                     // have at least the terminating
                                     // NULL in [1]
      }

      prog = programnumber ? strtol(programnumber, NULL, 10) : -1;

      if(!programname || programname[0] == '\0' || prog < 0)
      {
        dt_print_nts(DT_DEBUG_OPENCL,
                 "[dt_opencl_device_init] malformed entry in programs.conf `%s';"
                 " ignoring it\n", confentry);
        continue;
      }

      snprintf(filename, PATH_MAX * sizeof(char),
               "%s" G_DIR_SEPARATOR_S "%s", kerneldir, programname);
      snprintf(binname, PATH_MAX * sizeof(char),
               "%s" G_DIR_SEPARATOR_S "%s.bin", cachedir, programname);
      dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
               "[dt_opencl_device_init] testing program `%s'\n", programname);
      gboolean loaded_cached;
      char md5sum[33];
      if(_opencl_load_program(dev, prog, programname, filename, binname, cachedir,
                              md5sum, includemd5, &loaded_cached)
         && _opencl_build_program(dev, prog, binname, cachedir, md5sum, loaded_cached))
      {
        dt_print_nts(DT_DEBUG_OPENCL,
                 "[dt_opencl_device_init] failed to compile program `%s'\n", programname);
        fclose(f);
        g_strfreev(tokens);
        res = TRUE;
        goto end;
      }

      g_strfreev(tokens);
    }

    fclose(f);
    dt_print_nts(DT_DEBUG_OPENCL,
                 "   KERNEL LOADING TIME:      %.4lf sec\n", dt_get_lap_time(&tstart));
  }
  else
  {
    dt_print_nts(DT_DEBUG_OPENCL,
                 "[dt_opencl_device_init] could not open `%s'\n", filename);
    res = TRUE;
    goto end;
  }
  for(int n = 0; n < DT_OPENCL_MAX_INCLUDES; n++) g_free(includemd5[n]);
  res = FALSE;

end:
  // we always write the device config to keep track of disabled devices
  _opencl_write_device_config(dev);

  if(cl->dev[dev].cname)
  {
    dt_opencl_found_t *found = calloc(1, sizeof(dt_opencl_found_t));
    found->cname = g_strdup(cl->dev[dev].cname);
    found->name = g_strdup(cl->dev[dev].fullname);
    found->unified_memory = cl->dev[dev].unified_memory;
    found->devid = res ? -1 : dev;
    cl->found = g_list_append(cl->found, found);
  }

  free(device_name);
  free(device_name_cleaned);
  free(fullname);
  free(cname);
  free(pname);
  free(vendor);
  free(driverversion);
  free(deviceversion);

  free(dtcache);
  free(cachedir);
  free(alnum_fullname);
  free(drvversion);
  free(platform_display_name);
  free(platform_name);
  free(platform_vendor);

  free(filename);
  free(confentry);
  free(binname);

  return res;
}

static void _cleanup_cl_device_context(dt_opencl_t *cl, const int i)
{
  for(int k = 0; k < DT_OPENCL_MAX_KERNELS; k++)
  {
    if(cl->dev[i].kernel_used[k])
      (cl->dlocl->symbols->dt_clReleaseKernel)(cl->dev[i].kernel[k]);
  }

  for(int k = 0; k < DT_OPENCL_MAX_PROGRAMS; k++)
  {
    if(cl->dev[i].program_used[k])
      (cl->dlocl->symbols->dt_clReleaseProgram)(cl->dev[i].program[k]);
  }

  (cl->dlocl->symbols->dt_clReleaseCommandQueue)(cl->dev[i].cmd_queue);
  (cl->dlocl->symbols->dt_clReleaseContext)(cl->dev[i].context);
}

static void _cleanup_cl_device_mem(dt_opencl_t *cl, const int i)
{
  if(cl->dev[i].use_events)
  {
    dt_opencl_events_reset(i);
    free(cl->dev[i].eventlist);
    free(cl->dev[i].eventtags);
  }

  free((void *)(cl->dev[i].fullname));
  free((void *)(cl->dev[i].device_version));
  free((void *)(cl->dev[i].platform));
  free((void *)(cl->dev[i].cname));
  free((void *)(cl->dev[i].options));
  free((void *)(cl->dev[i].cflags));
  g_free((void *)(cl->dev[i].avoid));
}

void dt_opencl_init(dt_opencl_t *cl,
                    const int options,
                    const gboolean print_statistics)
{
  const gboolean exclude_opencl = options & DT_OPENCL_OPTION_EXCLUDE;
  g_list_free_full(cl->found, _opencl_found_free);
  cl->found = NULL;
  dt_pthread_mutex_init(&cl->lock);
  g_mutex_init(&cl->device_lock);
  g_cond_init(&cl->device_cond);
  cl->inited = FALSE;
  cl->enabled = FALSE;
  cl->stopped = FALSE;
  cl->error_count = 0;
  dt_sys_resources_t *res = &darktable.dtresources;
  /** Avoid using the OpenCL fast mode if darktable has been started with "reference" level
      helping with debugging and reliable integration test results.
  */
  cl->fastcl = res->level != -1 && dt_conf_get_bool("opencl_fast");
  cl->fast_tiling = options & DT_OPENCL_OPTION_FAST_TILE;
  cl->no_fast_tiling = (options & DT_OPENCL_OPTION_NOFAST_TILE) || dt_conf_get_bool("no_opencl_fast_tiling");
  cl->spurious = options & DT_OPENCL_OPTION_SPURIOS;
  cl->migrate = options & DT_OPENCL_OPTION_MIGRATE;
#if CL_TARGET_OPENCL_VERSION >= 300
  cl->api30 = TRUE;
#else
  cl->api30 = FALSE;
#endif
  cl->print_statistics = print_statistics;

  // we might want to show an opencl error
  char *logerror = NULL;
  const gboolean opencl_requested = dt_conf_get_bool("opencl");

  cl->crc = 5781;
  cl->dlocl = NULL;
  cl->dev_priority_image = NULL;
  cl->dev_priority_preview = NULL;
  cl->dev_priority_preview2 = NULL;
  cl->dev_priority_export = NULL;
  cl->dev_priority_thumbnail = NULL;

  cl_platform_id *all_platforms = NULL;
  cl_uint *all_num_devices = NULL;

  char *platform_name = calloc(DT_OPENCL_CBUFFSIZE, sizeof(char));
  char *platform_vendor = calloc(DT_OPENCL_CBUFFSIZE, sizeof(char));
  char *platform_key = calloc(DT_OPENCL_CBUFFSIZE, sizeof(char));

  if(exclude_opencl)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_init] opencl disabled by --disable-opencl\n");
    goto finally;
  }

  if(!opencl_requested)
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_init] opencl disabled via darktable preferences\n");

  // look for explicit definition of opencl_runtime library in preferences
  const char *library = dt_conf_get_string_const("opencl_library");

  // dynamically load opencl runtime and bind required symbols and test it
  cl->dlocl = dt_dlopencl_init(library);
  if(cl->dlocl == NULL)
  {
    logerror = _("no working OpenCL library found");
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_init] no working opencl '%s' library found."
             " Continue with opencl disabled\n",
             (strlen(library) == 0) ? "default path" : library);
    goto finally;
  }
  else
  {
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_init] opencl library '%s' found on your system and loaded,"
             " preference '%s'\n",
             cl->dlocl->library,
             (strlen(library) == 0) ? "default path" : library);
  }

  all_platforms = malloc(sizeof(cl_platform_id) * DT_OPENCL_MAX_PLATFORMS);
  all_num_devices = malloc(sizeof(cl_uint) * DT_OPENCL_MAX_PLATFORMS);

  cl_uint num_platforms = 0;
  logerror= _("platform detection failed. some possible causes:\n"
              "  - OpenCL ICD (ocl-icd) missing,\n"
              "  - previous OpenCL errors leading to blocked devices,\n"
              "  - power management problems,\n"
              "  - buggy drivers,\n"
              "  - no OpenCL driver installed,\n"
              "  - multiple drivers installed per platform\n");

  cl_int err = (cl->dlocl->symbols->dt_clGetPlatformIDs)(0, NULL, &num_platforms);
  if((err != CL_SUCCESS) || (num_platforms == 0))
  {
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_init] %i platforms detected, error: %s\n",
             num_platforms, cl_errstr(err));
    goto finally;
  }

  num_platforms = 0;
  err = (cl->dlocl->symbols->dt_clGetPlatformIDs)
    (DT_OPENCL_MAX_PLATFORMS, all_platforms, &num_platforms);
  if(err != CL_SUCCESS)
  {
    dt_control_log(_("couldn't get platform ID.\n"
                     "check your OpenCL ICD loader (ocl-icd)"));
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_init] could not get platforms IDs: %s. Check your ICD loader\n", cl_errstr(err));
    goto finally;
  }
  if(num_platforms == 0)
  {
    dt_control_log(_("no valid OpenCL platform found.\n"
                     "check your OpenCL ICD loader (ocl-icd)"));
    dt_print_nts(DT_DEBUG_OPENCL, "[opencl_init] no opencl platform available\n");
    goto finally;
  }

  logerror = NULL;
  dt_print_nts(DT_DEBUG_OPENCL,
           "[opencl_init] found %d platform%s\n",
           num_platforms, num_platforms > 1 ? "s" : "");

  // safety check for platforms; we must not have several versions for the same platform
  if(num_platforms)
  {
    char *platforms = calloc(num_platforms, sizeof(char) * DT_OPENCL_CBUFFSIZE);
    for(int n = 0; n < num_platforms && platforms; n++)
    {
      cl_platform_id platform = all_platforms[n];
      if((cl->dlocl->symbols->dt_clGetPlatformInfo)
        (platform, CL_PLATFORM_NAME, DT_OPENCL_CBUFFSIZE, platforms + n * DT_OPENCL_CBUFFSIZE, NULL) != CL_SUCCESS)
        break;

      for(int k = 0; k < n; k++)
      {
        if(!strcmp(platforms + n * DT_OPENCL_CBUFFSIZE, platforms + k * DT_OPENCL_CBUFFSIZE))
        dt_print_nts(DT_DEBUG_OPENCL,
           "[opencl_init] WARNING possibly a multiple platform problem for `%s'\n",
           platforms + n * DT_OPENCL_CBUFFSIZE);
      }
    }
    free(platforms);
  }

  for(int n = 0; n < num_platforms; n++)
  {
    cl_platform_id platform = all_platforms[n];
    // get the number of GPU devices available to the platforms the
    // other common option is CL_DEVICE_TYPE_GPU/CPU (but the latter
    // doesn't work with the nvidia drivers)

    const cl_int errn = (cl->dlocl->symbols->dt_clGetPlatformInfo)
        (platform, CL_PLATFORM_NAME, DT_OPENCL_CBUFFSIZE, platform_name, NULL);
    const cl_int errv = (cl->dlocl->symbols->dt_clGetPlatformInfo)
        (platform, CL_PLATFORM_VENDOR, DT_OPENCL_CBUFFSIZE, platform_vendor, NULL);

    gboolean valid_platform = FALSE;
    if(errn == CL_SUCCESS)
    {
      snprintf(platform_key, DT_OPENCL_CBUFFSIZE, "%s", "clplatform_");
      const int len = MIN(strlen(platform_name), DT_OPENCL_CBUFFSIZE);
      int j = strlen(platform_key);
      // remove non-alphanumeric chars from platform name
      for(int i = 0; i < len; i++)
        if(isalnum(platform_name[i])) platform_key[j++] = tolower(platform_name[i]);
      platform_key[j] = 0;

      if(dt_conf_key_exists(platform_key))
        // PoCL used to be one of the other platforms, so that still enables it
        valid_platform = dt_conf_get_bool(platform_key)
          || (strcmp(platform_key, "clplatform_portablecomputinglanguage") == 0
              && dt_conf_get_bool("clplatform_other"));
      /* In some cases it is safe to assume platform aliases instead of adding
          an additional conf key or falling back to clplatform_other
      */
      else if((strcmp(platform_key, "clplatform_intelropenclgraphics") == 0)
           || (strcmp(platform_key, "clplatform_intelropenclgraphicsintegrated") == 0)
           || (strcmp(platform_key, "clplatform_intelropenclgraphicsdiscrete") == 0)
           || (strcmp(platform_key, "clplatform_intelropencluhdgraphics") == 0)
           || (strcmp(platform_key, "clplatform_intelropenclirisgraphics") == 0)
           || (strcmp(platform_key, "clplatform_intelropenclirisprographics") == 0))
        valid_platform = dt_conf_get_bool("clplatform_intelropenclhdgraphics");
      else
        valid_platform = dt_conf_get_bool("clplatform_other");
    }

    err = (cl->dlocl->symbols->dt_clGetDeviceIDs)
      (platform, CL_DEVICE_TYPE_ALL, 0, NULL, &(all_num_devices[n]));

    if(err != CL_SUCCESS || !valid_platform)
    {
      if(!valid_platform)
      {
        dt_print_nts(DT_DEBUG_OPENCL,
                 "[check platform] platform '%s' with key '%s' is NOT active\n",
                 platform_name, platform_key);
      }
      else if((errn == CL_SUCCESS) && (errv == CL_SUCCESS))
        dt_print_nts(DT_DEBUG_OPENCL,
                 "[opencl_init] no devices found for %s (vendor) - %s (name)\n",
                 platform_vendor, platform_name);
      else
      {
        dt_print_nts(DT_DEBUG_OPENCL,
                 "[opencl_init] no devices found for unknown platform\n");
        logerror = _("no devices found for unknown platform");
      }
      all_num_devices[n] = 0;
    }
    else
    {
      char profile[64] = { 0 };
      size_t profile_size;
      err = (cl->dlocl->symbols->dt_clGetPlatformInfo)
        (platform, CL_PLATFORM_PROFILE, 64, profile, &profile_size);
      if(err != CL_SUCCESS)
      {
        all_num_devices[n] = 0;
        dt_print_nts(DT_DEBUG_OPENCL,
                 "[opencl_init] could not get profile for platform '%s': %s\n",
                 platform_name, cl_errstr(err));
      }
      else
      {
        if(strcmp("FULL_PROFILE", profile) != 0)
        {
          all_num_devices[n] = 0;
          dt_print_nts(DT_DEBUG_OPENCL,
                   "[opencl_init] platform '%s' is not FULL_PROFILE\n",
                   platform_name);
        }
      }
    }
  }

  cl_uint num_devices = 0;
  for(int n = 0; n < num_platforms; n++) num_devices += all_num_devices[n];

  // create the device list
  cl_device_id *devices = NULL;
  if(num_devices)
  {
    cl->dev = (dt_opencl_device_t *)malloc(sizeof(dt_opencl_device_t) * num_devices);
    devices = (cl_device_id *)malloc(sizeof(cl_device_id) * num_devices);
    if(!cl->dev || !devices)
    {
      free(cl->dev);
      cl->dev = NULL;
      free(devices);
      devices = NULL;
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_init] could not allocate memory for device resources\n");
      logerror = _("not enough memory for OpenCL devices");
      goto finally;
    }
  }

  cl_device_id *devs = devices;
  for(int n = 0; n < num_platforms; n++)
  {
    if(all_num_devices[n])
    {
      cl_platform_id platform = all_platforms[n];
      err = (cl->dlocl->symbols->dt_clGetDeviceIDs)(platform,
                                                    CL_DEVICE_TYPE_ALL,
                                                    all_num_devices[n],
                                                    devs,
                                                    NULL);
      if(err != CL_SUCCESS)
      {
        num_devices -= all_num_devices[n];
        dt_print_nts(DT_DEBUG_OPENCL,
                 "[opencl_init] could not get devices list: %s\n",
                 cl_errstr(err));
      }
      devs += all_num_devices[n];
    }
  }
  devs = NULL;

  dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_init] found %d device%s\n",
               num_devices, num_devices > 1 ? "s" : "");
  if(num_devices == 0)
  {
    if(devices)
    {
      free(devices);
      devices = NULL;
    }
    logerror = _("no OpenCL devices found");
    goto finally;
  }

  // number the devices dedicated-memory GPUs first, then unified-memory
  // ones, then CPU devices, as the driver's order says nothing about
  // speed: macOS lists its CPU device, then the integrated GPU, then the
  // discrete one. The default priorities give device 0 to the darkroom
  // and export pipes
  int *rank = malloc(sizeof(int) * num_devices);
  int *driver_id = malloc(sizeof(int) * num_devices);
  if(rank && driver_id)
  {
    for(int k = 0; k < num_devices; k++)
    {
      rank[k] = _opencl_device_rank(cl, devices[k]);
      driver_id[k] = k;
    }
    for(int k = 1; k < num_devices; k++)
    {
      const cl_device_id d = devices[k];
      const int r = rank[k];
      const int id = driver_id[k];
      int j = k - 1;
      for(; j >= 0 && rank[j] > r; j--)
      {
        devices[j + 1] = devices[j];
        rank[j + 1] = rank[j];
        driver_id[j + 1] = driver_id[j];
      }
      devices[j + 1] = d;
      rank[j + 1] = r;
      driver_id[j + 1] = id;
    }
  }
  else
  {
    free(driver_id);
    driver_id = NULL;
  }
  free(rank);

  int dev = 0;
  for(int k = 0; k < num_devices; k++)
  {
    cl->dev[dev].driver_id = driver_id ? driver_id[k] : k;
    if(_opencl_device_init(cl, dev, devices, k))
      continue;
    // increase dev only if _opencl_device_init was successful
    ++dev;
  }
  free(devices);
  devices = NULL;
  free(driver_id);

  if(dev > 0)
  {
    cl->num_devs = dev;
    cl->inited = TRUE;
    cl->enabled = opencl_requested;
    memset(cl->mandatory, 0, sizeof(cl->mandatory));
    cl->dev_priority_image = (int *)malloc(sizeof(int) * (dev + 1));
    cl->dev_priority_preview = (int *)malloc(sizeof(int) * (dev + 1));
    cl->dev_priority_preview2 = (int *)malloc(sizeof(int) * (dev + 1));
    cl->dev_priority_export = (int *)malloc(sizeof(int) * (dev + 1));
    cl->dev_priority_thumbnail = (int *)malloc(sizeof(int) * (dev + 1));

    // only check successful malloc in debug mode; darktable will
    // crash anyhow sooner or later if mallocs that small would fail
    assert(cl->dev_priority_image != NULL
           && cl->dev_priority_preview != NULL
           && cl->dev_priority_preview2 != NULL
           && cl->dev_priority_export != NULL
           && cl->dev_priority_thumbnail != NULL);

    dt_print_nts(DT_DEBUG_OPENCL,
                 "[opencl_init] OpenCL successfully initialized."
                 " internal numbers and names of available devices:\n");
    for(int i = 0; i < dev; i++)
      dt_print_nts(DT_DEBUG_OPENCL, "[opencl_init]\t\t%d\t'%s'\n", i, cl->dev[i].fullname);
  }
  else
  {
    logerror = _("no suitable OpenCL devices found");
    dt_print_nts(DT_DEBUG_OPENCL, "[opencl_init] no suitable devices found.\n");
  }

finally:
  dt_print_nts(DT_DEBUG_OPENCL,
           "[opencl_init] FINALLY: opencl PREFERENCE=%s is %sAVAILABLE and %sENABLED\n",
           STR_YESNO(opencl_requested),
           cl->inited ? "" : "NOT ",
           cl->enabled ? "" : "NOT ");
  if(cl->inited && cl->enabled)
  {
    // report some global settings if up & running
    dt_print_nts(DT_DEBUG_OPENCL, "[opencl_init] opencl_scheduling_profile: '%s'\n",
                dt_conf_get_string_const("opencl_scheduling_profile"));
    dt_print_nts(DT_DEBUG_OPENCL, "[opencl_init] opencl_device_priority: '%s'\n",
                dt_conf_get_string_const("opencl_device_priority"));
    dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_init] opencl_mandatory_timeout: %d\n",
               dt_conf_get_int("opencl_mandatory_timeout"));
  }

  if(logerror && opencl_requested)
  {
    dt_control_log(_("OpenCL initializing problem:\n%s\ndisabling OpenCL for now"), logerror);
    dt_conf_set_bool("opencl", FALSE);
  }

  if(cl->inited)
  {
    dt_capabilities_add("opencl");
    if(cl->num_devs > 1)
      dt_capabilities_add("multiopencl");
    cl->blendop = dt_develop_blend_init_cl_global();
    cl->bilateral = dt_bilateral_init_cl_global();
    cl->bilinear = dt_bilinear_init_cl_global();
    cl->gaussian = dt_gaussian_init_cl_global();
    cl->interpolation = dt_interpolation_init_cl_global();
    cl->dng_gain_map = dt_dng_gain_map_init_cl_global();
    cl->local_laplacian = dt_local_laplacian_init_cl_global();
    cl->dwt = dt_dwt_init_cl_global();
    cl->color_picker = dt_color_picker_init_cl_global();
    cl->heal = dt_heal_init_cl_global();
    cl->colorspaces = dt_colorspaces_init_cl_global();
    cl->guided_filter = dt_guided_filter_init_cl_global();
    cl->histogram = dt_histogram_init_cl_global();

    char checksum[64];
    snprintf(checksum, sizeof(checksum), "%u", cl->crc);
    const char *oldchecksum = dt_conf_get_string_const("opencl_checksum");

    const gboolean manually = strcasecmp(oldchecksum, "OFF") == 0;
    const gboolean newcheck = g_strcmp0(oldchecksum, checksum) != 0;
    // check if the list of existing OpenCL devices (indicated by
    // checksum != oldchecksum) has changed
    if(newcheck && !manually)
    {
      dt_conf_set_string("opencl_checksum", checksum);
      // only reset "multiple GPUs" when the system no longer has multiple devices
      if(_opencl_get_scheduling_profile() == OPENCL_PROFILE_MULTIPLE_GPUS
         && cl->num_devs <= 1)
      {
        dt_conf_set_string("opencl_scheduling_profile", "default");
        dt_print_nts(DT_DEBUG_OPENCL,
                 "[opencl_init] set scheduling profile to default, setup has changed\n");
        dt_control_log(_("OpenCL scheduling profile set to default, setup has changed"));
      }
    }
    // apply config settings for scheduling profile: sets device
    // priorities and pixelpipe synchronization timeout
    dt_opencl_scheduling_profile_t profile = _opencl_get_scheduling_profile();
    _opencl_apply_scheduling_profile(profile);
  }
  else // initialization failed
  {
    for(int i = 0; cl->dev && i < cl->num_devs; i++)
    {
      _cleanup_cl_device_context(cl, i);
      _cleanup_cl_device_mem(cl, i);
    }
  }

  free(all_num_devices);
  free(all_platforms);
  free(platform_name);
  free(platform_vendor);
  free(platform_key);

  dt_opencl_update_settings();
}

void dt_opencl_cleanup(dt_opencl_t *cl)
{
  if(cl->inited)
  {
    dt_develop_blend_free_cl_global(cl->blendop);
    dt_bilateral_free_cl_global(cl->bilateral);
    dt_bilinear_free_cl_global(cl->bilinear);
    dt_gaussian_free_cl_global(cl->gaussian);
    dt_interpolation_free_cl_global(cl->interpolation);
    dt_dng_gain_map_free_cl_global(cl->dng_gain_map);
    dt_dwt_free_cl_global(cl->dwt);
    dt_color_picker_free_cl_global(cl->color_picker);
    dt_heal_free_cl_global(cl->heal);
    dt_colorspaces_free_cl_global(cl->colorspaces);
    dt_guided_filter_free_cl_global(cl->guided_filter);
    dt_histogram_free_cl_global(cl->histogram);
    dt_local_laplacian_free_cl_global(cl->local_laplacian);
    for(int i = 0; i < cl->num_devs; i++)
    {
      _cleanup_cl_device_context(cl, i);
      if(cl->print_statistics && (darktable.unmuted & DT_DEBUG_MEMORY))
      {
        dt_print_nts(DT_DEBUG_OPENCL,
                     "[opencl_summary_statistics] device '%s' id=%d:"
                     " peak memory usage %zu MB\n",
                     cl->dev[i].fullname, i,
                     cl->dev[i].peak_memory / DT_MEGA);
      }

      if(cl->print_statistics && cl->dev[i].use_events)
      {
        if(cl->dev[i].totalevents)
        {
          dt_print_nts(DT_DEBUG_OPENCL,
                       "[opencl_summary_statistics] device '%s' id=%d:"
                       " %d out of %d event%s %s "
                       "successful and %d events lost. max event=%d\n",
                       cl->dev[i].fullname, i,
                       cl->dev[i].totalsuccess,
                       cl->dev[i].totalevents,
                       cl->dev[i].totalevents > 1 ? "s" : "",
                       cl->dev[i].totalsuccess > 1 ? "were" : "was",
                       cl->dev[i].totallost,
                       cl->dev[i].maxeventslot);
        }
        else
        {
          dt_print_nts(DT_DEBUG_OPENCL,
                       "[opencl_summary_statistics] device '%s' id=%d: NOT utilized\n",
                       cl->dev[i].fullname, i);
        }
      }
      _cleanup_cl_device_mem(cl, i);
    }

    free(cl->dev_priority_image);
    free(cl->dev_priority_preview);
    free(cl->dev_priority_preview2);
    free(cl->dev_priority_export);
    free(cl->dev_priority_thumbnail);
  }

  if(cl->dlocl)
  {
    dt_dlopencl_close(cl->dlocl);
  }

  free(cl->dev);
  g_list_free_full(cl->found, _opencl_found_free);
  cl->found = NULL;
  g_cond_clear(&cl->device_cond);
  g_mutex_clear(&cl->device_lock);
  dt_pthread_mutex_destroy(&cl->lock);
}

static const char *_opencl_get_vendor_by_id(const unsigned int id)
{
  const char *vendor;

  switch(id)
  {
    case DT_OPENCL_VENDOR_AMD:
      vendor = "AMD";
      break;
    case DT_OPENCL_VENDOR_NVIDIA:
      vendor = "NVIDIA";
      break;
    case DT_OPENCL_VENDOR_INTEL:
      vendor = "INTEL";
      break;
    case DT_OPENCL_VENDOR_APPLE:
      vendor = "APPLE";
      break;
    default:
      vendor = "UNKNOWN";
  }

  return vendor;
}

gboolean dt_opencl_finish(const int devid)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid <= DT_DEVICE_CPU) return FALSE;

  const cl_int err = (cl->dlocl->symbols->dt_clFinish)(cl->dev[devid].cmd_queue);

  // take the opportunity to release some event handles, but without printing
  // summary statistics
  const cl_int success = dt_opencl_events_flush(devid, FALSE);

  return (err == CL_SUCCESS && success == CL_SUCCESS);
}

gboolean dt_opencl_finish_sync_pipe(const int devid,
                                    const int pipetype)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid <= DT_DEVICE_CPU) return FALSE;

  const gboolean exporting = pipetype & DT_DEV_PIXELPIPE_EXPORT;
  const gboolean asyncmode = cl->dev[devid].asyncmode;

  if(!asyncmode || exporting)
    return dt_opencl_finish(devid);
  else
    return TRUE;
}

static int _take_from_list(int *list,
                           const int value)
{
  int result = -1;

  while(*list != -1 && *list != value) list++;
  result = *list;

  while(*list != -1)
  {
    *list = *(list + 1);
    list++;
  }

  return result;
}

static int _device_by_cname(const char *name)
{
  dt_opencl_t *cl = darktable.opencl;
  char tmp[2048] = { 0 };
  int result = -1;

  _ascii_str_canonical(name, tmp, sizeof(tmp));

  for(int i = 0; i < cl->num_devs; i++)
  {
    if(!strcmp(tmp, cl->dev[i].cname))
    {
      result = i;
      break;
    }
  }

  return result;
}


static char *_ascii_str_canonical(const char *in,
                                  char *out,
                                  int maxlen)
{
  if(out == NULL)
  {
    maxlen = strlen(in) + 1;
    out = malloc(maxlen);
    if(out == NULL) return NULL;
  }

  int len = 0;

  while(*in != '\0' && len < maxlen - 1)
  {
    int n = strcspn(in, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
    in += n;
    if(n != 0) continue;
    out[len] = tolower(*in);
    len++;
    in++;
  }
  out[len] = '\0';

  return out;
}


static char *_strsep(char **stringp,
                     const char *delim)
{
  char *begin, *end;

  begin = *stringp;
  if(begin == NULL) return NULL;

  if(delim[0] == '\0' || delim[1] == '\0')
  {
    char ch = delim[0];

    if(ch == '\0')
      end = NULL;
    else
    {
      if(*begin == ch)
        end = begin;
      else if(*begin == '\0')
        end = NULL;
      else
        end = strchr(begin + 1, ch);
    }
  }
  else
    end = strpbrk(begin, delim);

  if(end)
  {
    *end++ = '\0';
    *stringp = end;
  }
  else
    *stringp = NULL;

  return begin;
}


// parse a single token of priority string and store priorities in priority_list
static void _opencl_priority_parse(dt_opencl_t *cl,
                                   char *configstr,
                                   int *priority_list,
                                   gboolean *mandatory)
{
  const int devs = cl->num_devs;
  int count = 0;
  int *full = malloc(sizeof(int) * (devs + 1));
  gboolean mnd = FALSE;

  // NULL or empty configstring?
  if(configstr == NULL || *configstr == '\0')
  {
    priority_list[0] = -1;
    *mandatory = FALSE;
    free(full);
    return;
  }

  // check if user wants us to force-use opencl device(s)
  if(configstr[0] == '+')
  {
    mnd = TRUE;
    configstr++;
  }

  // first start with a full list of devices to take from
  for(int i = 0; i < devs; i++) full[i] = i;
  full[devs] = -1;

  gchar **tokens = g_strsplit(configstr, ",", 0);
  gchar **tokens_ptr = tokens;

  while(tokens != NULL && *tokens_ptr != NULL && count < devs + 1 && full[0] != -1)
  {
    gchar *str = *tokens_ptr;
    int not = 0;
    int all = 0;

    switch(*str)
    {
      case '*':
        all = 1;
        break;
      case '!':
        not = 1;
        while(*str == '!') str++;
        break;
    }

    if(all)
    {
      // copy all remaining device numbers from full to priority list
      for(int i = 0; i < devs && full[i] != -1; i++)
      {
        priority_list[count] = full[i];
        count++;
      }
      full[0] = -1; // mark full list as empty
    }
    else if(*str != '\0')
    {
      char *endptr = NULL;

      // first check if str corresponds to an existing canonical device name
      long number = _device_by_cname(str);

      // if not try to convert string into decimal device number
      if(number < 0) number = strtol(str, &endptr, 10);

      // still not found or negative number given? set number to -1
      if(number < 0 || (number == 0 && endptr == str)) number = -1;

      // try to take number out of remaining device list
      int dev_number = _take_from_list(full, number);

      if(!not&&dev_number != -1)
      {
        priority_list[count] = dev_number;
        count++;
      }
    }

    tokens_ptr++;
  }

  g_strfreev(tokens);

  // terminate priority list with -1
  while(count < devs + 1) priority_list[count++] = -1;

  // opencl use can only be mandatory if at least one opencl device is given
  *mandatory = (priority_list[0] != -1) ? mnd : FALSE;

  free(full);
}

// parse a complete priority string
static void _opencl_priorities_parse(dt_opencl_t *cl,
                                     const char *configstr)
{
  char tmp[2048];
  int len = 0;

  // first get rid of all invalid characters
  while(*configstr != '\0' && len < sizeof(tmp) - 1)
  {
    const int n =
      strcspn(configstr,
              "/!,*+0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ");
    configstr += n;
    if(n != 0) continue;
    tmp[len] = *configstr;
    len++;
    configstr++;
  }
  tmp[len] = '\0';

  char *str = tmp;

  // now split config string into tokens, separated by '/' and parse
  // them one after the other
  char *prio = _strsep(&str, "/");
  _opencl_priority_parse(cl, prio, cl->dev_priority_image, &cl->mandatory[0]);

  prio = _strsep(&str, "/");
  _opencl_priority_parse(cl, prio, cl->dev_priority_preview, &cl->mandatory[1]);

  prio = _strsep(&str, "/");
  _opencl_priority_parse(cl, prio, cl->dev_priority_export, &cl->mandatory[2]);

  prio = _strsep(&str, "/");
  _opencl_priority_parse(cl, prio, cl->dev_priority_thumbnail, &cl->mandatory[3]);

  prio = _strsep(&str, "/");
  _opencl_priority_parse(cl, prio, cl->dev_priority_preview2, &cl->mandatory[4]);

  // preview2 is a reference view, never interactive: it must never block
  // the full darkroom pipe. Force non-mandatory even under profiles that
  // mark it mandatory (very fast GPU, multiple GPUs), so a busy device
  // yields it to CPU rather than making the full pipe wait its timeout.
  cl->mandatory[4] = FALSE;
}

// set device priorities according to config string
static void _opencl_update_priorities(const char *configstr)
{
  dt_opencl_t *cl = darktable.opencl;
  _opencl_priorities_parse(cl, configstr);

  dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_update_priorities] these are your device priorities:\n");
  dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_update_priorities]"
               " \t\timage\tpreview\texport\tthumbs\tpreview2\n");
  for(int i = 0; i < cl->num_devs; i++)
    dt_print_nts(DT_DEBUG_OPENCL,
                 "[opencl_update_priorities]\t\t%d\t%d\t%d\t%d\t%d\n",
                 cl->dev_priority_image[i],
                 cl->dev_priority_preview[i], cl->dev_priority_export[i],
                 cl->dev_priority_thumbnail[i], cl->dev_priority_preview2[i]);
  dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_update_priorities] show if opencl use is"
               " mandatory for a given pixelpipe:\n");
  dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_update_priorities]"
               " \t\timage\tpreview\texport\tthumbs\tpreview2\n");
  dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_update_priorities]\t\t%s\t%s\t%s\t%s\t%s\n",
               STR_YESNO(cl->mandatory[0]), STR_YESNO(cl->mandatory[1]),
               STR_YESNO(cl->mandatory[2]), STR_YESNO(cl->mandatory[3]),
               STR_YESNO(cl->mandatory[4]));
}

// wait briefly on the full darkroom pipe before falling back to CPU,
// so transient thumbnail or preview2 GPU locks do not trigger a 2-3x CPU slowdown
#define DT_OPENCL_FULL_WAIT_US (200 * 1000)

int dt_opencl_lock_device(const int pipetype)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited) return DT_DEVICE_CPU;

  dt_pthread_mutex_lock(&cl->lock);

  const size_t prio_size = sizeof(int) * (cl->num_devs + 1);
  int *priority = malloc(prio_size);
  gboolean mandatory;
  gboolean heavy = FALSE;
  const gboolean full_pipe = (pipetype & DT_DEV_PIXELPIPE_ANY) == DT_DEV_PIXELPIPE_FULL;

  switch(pipetype & DT_DEV_PIXELPIPE_ANY)
  {
    case DT_DEV_PIXELPIPE_FULL:
      memcpy(priority, cl->dev_priority_image, prio_size);
      mandatory = cl->mandatory[0];
      heavy = darktable.develop->late_scaling.enabled;
      break;
    case DT_DEV_PIXELPIPE_PREVIEW:
      memcpy(priority, cl->dev_priority_preview, prio_size);
      mandatory = cl->mandatory[1];
      break;
    case DT_DEV_PIXELPIPE_EXPORT:
      memcpy(priority, cl->dev_priority_export, prio_size);
      mandatory = cl->mandatory[2];
      heavy = TRUE;
      break;
    case DT_DEV_PIXELPIPE_THUMBNAIL:
      memcpy(priority, cl->dev_priority_thumbnail, prio_size);
      mandatory = cl->mandatory[3];
      break;
    case DT_DEV_PIXELPIPE_PREVIEW2:
      memcpy(priority, cl->dev_priority_preview2, prio_size);
      mandatory = cl->mandatory[4];
      heavy = darktable.develop->late_scaling.enabled;
      break;
    default:
      free(priority);
      priority = NULL;
      mandatory = FALSE;
  }

  dt_pthread_mutex_unlock(&cl->lock);

  if(priority)
  {
    if(priority[0] == DT_DEVICE_CPU)
    {
      free(priority);
      return DT_DEVICE_CPU;
    }

    const gint64 wait_us = mandatory
      ? (gint64)((heavy ? 10 : 1) * MAX(0, dt_conf_get_int("opencl_mandatory_timeout"))) * 5000
      : (full_pipe ? DT_OPENCL_FULL_WAIT_US : 0);
    const gint64 end_time = wait_us > 0 ? g_get_monotonic_time() + wait_us : 0;

    gboolean timed_out = FALSE;
    g_mutex_lock(&cl->device_lock);
    for(;;)
    {
      for(const int *prio = priority; *prio != DT_DEVICE_CPU; prio++)
      {
        if(!cl->dev[*prio].busy)
        {
          const int devid = *prio;
          cl->dev[devid].busy = TRUE;
          g_mutex_unlock(&cl->device_lock);
          free(priority);
          return devid;
        }
      }

      if(wait_us <= 0 || timed_out)
        break;

      timed_out = !g_cond_wait_until(&cl->device_cond, &cl->device_lock, end_time);
    }
    g_mutex_unlock(&cl->device_lock);

    if(mandatory)
      dt_print(DT_DEBUG_OPENCL,
               "[opencl_lock_device] reached opencl_mandatory_timeout trying"
               " to lock mandatory device, fallback to CPU");
    else if(full_pipe)
      dt_print(DT_DEBUG_OPENCL,
               "[opencl_lock_device] timed out waiting for GPU on full pipe,"
               " fallback to CPU");
  }
  else
  {
    // only a fallback if a new pipe type would be added and we forget
    // to take care of it in opencl.c
    g_mutex_lock(&cl->device_lock);
    for(int try_dev = 0; try_dev < cl->num_devs; try_dev++)
    {
      // get first currently unused processor
      if(!cl->dev[try_dev].busy)
      {
        cl->dev[try_dev].busy = TRUE;
        g_mutex_unlock(&cl->device_lock);
        return try_dev;
      }
    }
    g_mutex_unlock(&cl->device_lock);
  }

  free(priority);

  // use CPU processing, if no free device:
  return DT_DEVICE_CPU;
}

void dt_opencl_unlock_device(const int devid)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited) return;
  if(devid > DT_DEVICE_CPU && devid < cl->num_devs)
  {
    g_mutex_lock(&cl->device_lock);
    cl->dev[devid].busy = FALSE;
    g_cond_broadcast(&cl->device_cond);
    g_mutex_unlock(&cl->device_lock);
  }
}

static FILE *_fopen_stat(const char *filename, struct stat *st)
{
  FILE *f = g_fopen(filename, "rb");
  if(!f)
  {
    dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl_fopen_stat] could not open file `%s'\n", filename);
    return NULL;
  }
  const int fd = fileno(f);
  if(fstat(fd, st) < 0)
  {
    dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl_fopen_stat] could not stat file `%s'\n", filename);
    return NULL;
  }
  return f;
}

static void _opencl_md5sum(const char **files,
                           char **md5sums)
{
  char kerneldir[PATH_MAX] = { 0 };
  char filename[PATH_MAX] = { 0 };
  dt_loc_get_kerneldir(kerneldir, sizeof(kerneldir));

  for(int n = 0; n < DT_OPENCL_MAX_INCLUDES; n++, files++, md5sums++)
  {
    if(!*files)
    {
      *md5sums = NULL;
      continue;
    }

    snprintf(filename, sizeof(filename), "%s" G_DIR_SEPARATOR_S "%s", kerneldir, *files);

    struct stat filestat;
    FILE *f = _fopen_stat(filename, &filestat);

    if(!f)
    {
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_md5sums] could not open file `%s'\n", filename);
      *md5sums = NULL;
      continue;
    }

    const size_t filesize = filestat.st_size;
    char *file = malloc(filesize);

    if(!file)
    {
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_md5sums] could not allocate buffer for file `%s'\n", filename);
      *md5sums = NULL;
      fclose(f);
      continue;
    }

    const size_t rd = fread(file, sizeof(char), filesize, f);
    fclose(f);

    if(rd != filesize)
    {
      free(file);
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_md5sums] could not read all of file `%s'\n", filename);
      *md5sums = NULL;
      continue;
    }

    *md5sums = g_compute_checksum_for_data(G_CHECKSUM_MD5, (guchar *)file, filesize);

    free(file);
  }
}

// returns TRUE in case of an success
static gboolean _opencl_load_program(const int dev,
                                     const int prog,
                                     const char *programname,
                                     const char *filename,
                                     const char *binname,
                                     const char *cachedir,
                                     char *md5sum,
                                     char **includemd5,
                                     gboolean *loaded_cached)
{
  cl_int err;
  dt_opencl_t *cl = darktable.opencl;

  struct stat filestat, cachedstat;
  *loaded_cached = FALSE;

  if(prog < 0 || prog >= DT_OPENCL_MAX_PROGRAMS)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_load_source] invalid program number `%d' of file `%s'\n", prog,
             filename);
    return FALSE;
  }

  if(cl->dev[dev].program_used[prog])
  {
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_load_source] program number `%d' already in use"
             " when loading file `%s'\n", prog,
             filename);
    return FALSE;
  }

  FILE *f = _fopen_stat(filename, &filestat);
  if(!f) return FALSE;

  const size_t filesize = filestat.st_size;
  char *file = malloc(filesize + 2048);
  size_t rd = 0;
  if(file)
    rd = fread(file, sizeof(char), filesize, f);
  fclose(f);
  if(rd != filesize)
  {
    free(file);
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_load_source] could not read all"
             " of file `%s' for program number %d\n",
      filename, prog);
    return FALSE;
  }

  char *start = file + filesize;
  char *end = start + 2048;
  size_t len;

  cl_device_id devid = cl->dev[dev].devid;

  // We include driver & platform version in checksum
  (cl->dlocl->symbols->dt_clGetDeviceInfo)
    (devid, CL_DRIVER_VERSION, end - start, start, &len);
  start += len;

  cl_platform_id platform;
  (cl->dlocl->symbols->dt_clGetDeviceInfo)
    (devid, CL_DEVICE_PLATFORM, sizeof(cl_platform_id), &platform, NULL);

  (cl->dlocl->symbols->dt_clGetPlatformInfo)
    (platform, CL_PLATFORM_VERSION, end - start, start, &len);
  start += len;

  // Include compiler flags for checksum
  len = g_strlcpy(start, cl->dev[dev].cflags, end - start);
  start += len;

  start[0] = cl->fastcl;
  start += 1;

  /* make sure that the md5sums of all the includes are applied as well */
  for(int n = 0; n < DT_OPENCL_MAX_INCLUDES; n++)
  {
    if(!includemd5[n]) continue;
    len = g_strlcpy(start, includemd5[n], end - start);
    start += len;
  }

  char *source_md5 =
      g_compute_checksum_for_data(G_CHECKSUM_MD5, (guchar *)file, start - file);
  g_strlcpy(md5sum, source_md5, 33);
  g_free(source_md5);

  file[filesize] = '\0';

  char linkedfile[PATH_MAX] = { 0 };
  ssize_t linkedfile_len = 0;

#if defined(_WIN32)
  // No symlinks on Windows
  // Have to figure out the name using the filename + md5sum
  char dup[PATH_MAX] = { 0 };
  snprintf(dup, sizeof(dup), "%s.%s", binname, md5sum);
  FILE *cached = _fopen_stat(dup, &cachedstat);
  g_strlcpy(linkedfile, md5sum, sizeof(linkedfile));
  linkedfile_len = strlen(md5sum);
#else
  FILE *cached = _fopen_stat(binname, &cachedstat);
#endif

  if(cached)
  {
#if !defined(_WIN32)
    linkedfile_len = readlink(binname, linkedfile, sizeof(linkedfile) - 1);
#endif // !defined(_WIN32)
    if(linkedfile_len > 0)
    {
      linkedfile[linkedfile_len] = '\0';

      if(strncmp(linkedfile, md5sum, 33) == 0)
      {
        // md5sum matches, load cached binary
        size_t cached_filesize = cachedstat.st_size;

        unsigned char *cached_content = malloc(cached_filesize + 1);
        if(cached_content)
          rd = fread(cached_content, sizeof(char), cached_filesize, cached);
        else
          rd = 0;
        if(rd != cached_filesize)
        {
          dt_print_nts(DT_DEBUG_OPENCL,
                   "[opencl_load_program] could not read all of file '%s' MD5: %s\n",
                   binname, md5sum);
        }
        else
        {
          cl->dev[dev].program[prog] = (cl->dlocl->symbols->dt_clCreateProgramWithBinary)(
              cl->dev[dev].context, 1, &(cl->dev[dev].devid), &cached_filesize,
                (const unsigned char **)&cached_content, NULL, &err);
          if(err != CL_SUCCESS)
          {
            dt_print_nts(DT_DEBUG_OPENCL,
                     "[opencl_load_program] could not load cached binary"
                     " program from file '%s' MD5: '%s'! (%s)\n",
                     binname, md5sum, cl_errstr(err));
          }
          else
          {
            cl->dev[dev].program_used[prog] = TRUE;
            *loaded_cached = TRUE;
          }
        }
        free(cached_content);
      }
    }
    fclose(cached);
  }


  if(*loaded_cached == FALSE)
  {
    // if loading cached was unsuccessful for whatever reason,
    // try to remove cached binary & link
#if !defined(_WIN32)
    if(linkedfile_len > 0)
    {
      char link_dest[PATH_MAX] = { 0 };
      snprintf(link_dest, sizeof(link_dest), "%s" G_DIR_SEPARATOR_S "%s",
               cachedir, linkedfile);
      g_unlink(link_dest);
    }
    g_unlink(binname);
#else
    // delete the file which contains the MD5 name
    g_unlink(dup);
#endif //!defined(_WIN32)

    dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl_load_program] could not load cached binary program,"
             " trying to compile source\n");

    dt_control_log(_("building OpenCL program %s for %s"),
                  programname, cl->dev[dev].fullname);
    cl->dev[dev].program[prog] = (cl->dlocl->symbols->dt_clCreateProgramWithSource)(
        cl->dev[dev].context, 1, (const char **)&file, &filesize, &err);
    free(file);
    if((err != CL_SUCCESS) || (cl->dev[dev].program[prog] == NULL))
    {
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_load_source] could not create program from file `%s' (%s)\n",
               filename, cl_errstr(err));
      return FALSE;
    }
    else
    {
      cl->dev[dev].program_used[prog] = TRUE;
    }
  }
  else
  {
    free(file);
    dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl_load_program] loaded cached"
             " binary program from file '%s' MD5: '%s'\n", binname, md5sum);
  }

  dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
           "[opencl_load_program] successfully loaded program from '%s' MD5: '%s'\n",
           filename, md5sum);

  return TRUE;
}

// return TRUE in case of an error condition
static gboolean _opencl_build_program(const int dev,
                                      const int prog,
                                      const char *binname,
                                      const char *cachedir,
                                      char *md5sum,
                                      const gboolean loaded_cached)
{
  if(prog < 0 || prog >= DT_OPENCL_MAX_PROGRAMS) return TRUE;

  dt_opencl_t *cl = darktable.opencl;
  cl_program program = cl->dev[dev].program[prog];

  /*  work-around for some AMD OpenCL compilers which would fail parsing certain
      numerical constants if locale is different from "C".
      Note: for safety we must either
        - use thread-safe glibc functions newlocale(), uselocale() freelocale()
        - do the locale switching for the current thread only,
          on Windows where there is no implementation of newlocale/uselocale.
  */

#if defined(WIN32)
    char *locale = strdup(setlocale(LC_ALL, NULL));
    _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
    setlocale(LC_ALL, "C");
#else
    locale_t nlocale = newlocale(LC_ALL_MASK, "C", (locale_t) 0);
    locale_t locale = uselocale(nlocale);
#endif

  cl_int err = (cl->dlocl->symbols->dt_clBuildProgram)
    (program, 1, &(cl->dev[dev].devid), cl->dev[dev].options, NULL, NULL);

#if defined(WIN32)
    if(locale)
    {
      setlocale(LC_ALL, locale);
      free(locale);
    }
    _configthreadlocale(_DISABLE_PER_THREAD_LOCALE);
#else
    uselocale(locale);
    freelocale(nlocale);
#endif

  if(err != CL_SUCCESS)
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_build_program] could not build program: %s\n", cl_errstr(err));
  else
    dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl_build_program] successfully built program\n");

  cl_build_status build_status;
  (cl->dlocl->symbols->dt_clGetProgramBuildInfo)(program, cl->dev[dev].devid,
                                                 CL_PROGRAM_BUILD_STATUS,
                                                 sizeof(cl_build_status),
                                                 &build_status, NULL);
  dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
           "[opencl_build_program] BUILD STATUS: %d\n", build_status);

  char *build_log;
  size_t ret_val_size;
  (cl->dlocl->symbols->dt_clGetProgramBuildInfo)(program, cl->dev[dev].devid,
                                                 CL_PROGRAM_BUILD_LOG, 0, NULL,
                                                 &ret_val_size);
  if(ret_val_size > 2 && ret_val_size < 0x100000) // we don't want to see nothing or crazy things
  {
    build_log = malloc(sizeof(char) * (ret_val_size + 1));
    if(build_log)
    {
      (cl->dlocl->symbols->dt_clGetProgramBuildInfo)(program, cl->dev[dev].devid,
                                                     CL_PROGRAM_BUILD_LOG,
                                                     ret_val_size, build_log, NULL);

      build_log[ret_val_size] = '\0';

      dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE, "BUILD LOG:\n");
      dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE, "%s\n", build_log);

      free(build_log);
    }
  }

  if(err != CL_SUCCESS)
    return TRUE;

  if(!loaded_cached)
  {
    dt_print_nts(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl_build_program] saving binary\n");

    cl_uint numdev = 0;
    err = (cl->dlocl->symbols->dt_clGetProgramInfo)(program, CL_PROGRAM_NUM_DEVICES,
                                                    sizeof(cl_uint),
                                                    &numdev, NULL);
    if(err != CL_SUCCESS)
    {
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_build_program] CL_PROGRAM_NUM_DEVICES failed: %s\n",
               cl_errstr(err));
      return TRUE;
    }

    cl_device_id *devices = malloc(sizeof(cl_device_id) * numdev);
    err = (cl->dlocl->symbols->dt_clGetProgramInfo)(program, CL_PROGRAM_DEVICES,
                                                    sizeof(cl_device_id) * numdev,
                                                    devices, NULL);
    if(err != CL_SUCCESS)
    {
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_build_program] CL_PROGRAM_DEVICES failed: %s\n", cl_errstr(err));
      free(devices);
      return TRUE;
    }

    size_t *binary_sizes = malloc(sizeof(size_t) * numdev);
    err = (cl->dlocl->symbols->dt_clGetProgramInfo)(program, CL_PROGRAM_BINARY_SIZES,
                                                    sizeof(size_t) * numdev,
                                                    binary_sizes, NULL);
    if(err != CL_SUCCESS)
    {
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_build_program] CL_PROGRAM_BINARY_SIZES failed: %s\n",
               cl_errstr(err));
      free(binary_sizes);
      free(devices);
      return TRUE;
    }

    unsigned char **binaries = malloc(sizeof(unsigned char *) * numdev);
    for(int i = 0; i < numdev; i++)
      binaries[i] = (unsigned char *)malloc(binary_sizes[i]);
    err = (cl->dlocl->symbols->dt_clGetProgramInfo)(program, CL_PROGRAM_BINARIES,
                                                    sizeof(unsigned char *) * numdev,
                                                    binaries, NULL);
    if(err != CL_SUCCESS)
    {
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_build_program] CL_PROGRAM_BINARIES failed: %s\n",
               cl_errstr(err));
      goto ret;
    }

    err = DT_OPENCL_DEFAULT_ERROR; // in case of a writing error we have this error
    for(int i = 0; i < numdev; i++)
    {
      if(cl->dev[dev].devid == devices[i])
      {
        char dup[PATH_MAX] = { 0 };
        g_strlcpy(dup, binname, sizeof(dup));
        char *bname = basename(dup);

        // save opencl compiled binary as md5sum-named file
        char filename[PATH_MAX] = { 0 };
#if defined(_WIN32)
        snprintf(filename, sizeof(filename), "%s" G_DIR_SEPARATOR_S "%s.%s",
                 cachedir, bname, md5sum);
#else
        snprintf(filename, sizeof(filename), "%s" G_DIR_SEPARATOR_S "%s",
                 cachedir, md5sum);
#endif //defined(_WIN32)
        FILE *f = g_fopen(filename, "wb");
        if(!f) goto ret;
        size_t bytes_written = fwrite(binaries[i], sizeof(char), binary_sizes[i], f);
        if(bytes_written != binary_sizes[i]) goto ret;
        fclose(f);

#if !defined(_WIN32)
        // create link (e.g. basic.cl.bin -> f1430102c53867c162bb60af6c163328)
        char cwd[PATH_MAX] = { 0 };
        if(!getcwd(cwd, sizeof(cwd))) goto ret;
        if(chdir(cachedir) != 0) goto ret;
        if(symlink(md5sum, bname) != 0) goto ret;
        if(chdir(cwd) != 0) goto ret;
#endif //!defined(_WIN32)
      }
    }
    err = CL_SUCCESS; // all writings done without an error

    ret:

    for(int i = 0; i < numdev; i++)
      free(binaries[i]);
    free(binaries);
    free(binary_sizes);
    free(devices);
    if(err != CL_SUCCESS)
      dt_print_nts(DT_DEBUG_OPENCL,
               "[dt_opencl_build_program] problems while writing OpenCL kernel files\n");
  }

  return err != CL_SUCCESS;
}

int dt_opencl_create_kernel(const int prog,
                            const char *name)
{
  dt_opencl_t *cl = darktable.opencl;

  static int k = 0;

  if(k >= DT_OPENCL_MAX_KERNELS)
  {
    dt_print_nts(DT_DEBUG_OPENCL,
             "[opencl_create_kernel] too many kernels! can't create kernel '%s'\n",
              name);
    return -1;
  }

  cl->name_saved[k] = name;
  cl->program_saved[k] = prog;

  return k++;
}


static gboolean _check_kernel(const int dev,
                              const int kernel)
{
  dt_opencl_t *cl = darktable.opencl;

  if(!cl->inited || dev <= DT_DEVICE_CPU) return FALSE;
  if(kernel < 0 || kernel >= DT_OPENCL_MAX_KERNELS) return FALSE;

  if(cl->dev[dev].kernel_used[kernel]) return TRUE;

  const int prog = cl->program_saved[kernel];
  if(prog < 0 || prog >= DT_OPENCL_MAX_PROGRAMS) return FALSE;
  dt_pthread_mutex_lock(&cl->lock);

  if(!cl->dev[dev].kernel_used[kernel]
     && cl->name_saved[kernel])
  {
    cl->dev[dev].kernel_used[kernel] = TRUE;
    cl_int err;
    cl->dev[dev].kernel[kernel] = (cl->dlocl->symbols->dt_clCreateKernel)
                                  (cl->dev[dev].program[prog], cl->name_saved[kernel], &err);
    if(err != CL_SUCCESS)
    {
      dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_create_kernel] could not create kernel `%s' for '%s' id=%d: (%s)\n",
               cl->name_saved[kernel], cl->dev[dev].fullname, dev, cl_errstr(err));
      cl->dev[dev].kernel_used[kernel] = FALSE;
      cl->name_saved[kernel] = NULL; // don't try again
      dt_pthread_mutex_unlock(&cl->lock);
      return FALSE;
    }
  }
  dt_pthread_mutex_unlock(&cl->lock);
  return TRUE;
}

void dt_opencl_free_kernel(const int kernel)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited) return;
  if(kernel < 0 || kernel >= DT_OPENCL_MAX_KERNELS) return;
  dt_pthread_mutex_lock(&cl->lock);
  for(int dev = 0; dev < cl->num_devs; dev++)
  {
    if(cl->dev[dev].kernel_used[kernel])
    {
      cl->dev[dev].kernel_used[kernel] = FALSE;
      (cl->dlocl->symbols->dt_clReleaseKernel)(cl->dev[dev].kernel[kernel]);
    }
  }
  dt_pthread_mutex_unlock(&cl->lock);
}

/** return max size in sizes[3]. */
int dt_opencl_get_max_work_item_sizes(const int dev,
                                      size_t *sizes)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || dev <= DT_DEVICE_CPU) return CL_DEVICE_NOT_AVAILABLE;
  return (cl->dlocl->symbols->dt_clGetDeviceInfo)(cl->dev[dev].devid,
                                                  CL_DEVICE_MAX_WORK_ITEM_SIZES,
                                                  sizeof(size_t) * 3, sizes, NULL);
}

/** return max size per dimension in sizes[3] and max total size in workgroupsize */
int dt_opencl_get_work_group_limits(const int dev,
                                    size_t *sizes,
                                    size_t *workgroupsize,
                                    unsigned long *localmemsize)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || dev <= DT_DEVICE_CPU) return CL_DEVICE_NOT_AVAILABLE;

  if(cl->dev[dev].local_size == 0) return CL_INVALID_WORK_DIMENSION;
  *localmemsize = cl->dev[dev].local_size;

  if(cl->dev[dev].workgroup_size == 0) return CL_INVALID_WORK_DIMENSION;
  *workgroupsize = cl->dev[dev].workgroup_size;

  return dt_opencl_get_max_work_item_sizes(dev, sizes);
}

/** return max workgroup size for a specific kernel */
int dt_opencl_get_kernel_work_group_size(const int dev,
                                         const int kernel,
                                         size_t *kernelworkgroupsize)
{
  if(!_check_kernel(dev, kernel)) return CL_DEVICE_NOT_AVAILABLE;

  dt_opencl_t *cl = darktable.opencl;
  return (cl->dlocl->symbols->dt_clGetKernelWorkGroupInfo)(cl->dev[dev].kernel[kernel],
                                                           cl->dev[dev].devid,
                                                           CL_KERNEL_WORK_GROUP_SIZE,
                                                           sizeof(size_t),
                                                           kernelworkgroupsize, NULL);
}

cl_int _opencl_set_kernel_arg(const int dev,
                              const int kernel,
                              const int num,
                              const size_t size,
                              const void *arg)
{
  if(!_check_kernel(dev, kernel)) return CL_INVALID_KERNEL;

  dt_opencl_t *cl = darktable.opencl;
  const cl_int err = (cl->dlocl->symbols->dt_clSetKernelArg)
    (cl->dev[dev].kernel[kernel], num, size, arg);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl_set_kernel_arg] error kernel `%s' (%i) on device %d: %s",
              darktable.opencl->name_saved[kernel], kernel, dev, cl_errstr(err));
  return err;
}

static int _opencl_set_kernel_args(const int dev,
                                   const int kernel,
                                   int num,
                                   va_list ap)
{
  static struct { const size_t marker; const size_t size; const void *ptr; }
    test = { CLWRAP(0, 0) };

  cl_int err = CL_SUCCESS;
  do
  {
    size_t marker = va_arg(ap, size_t);
    if(marker != test.marker)
    {
      dt_print(DT_DEBUG_OPENCL,
               "opencl parameters passed to opencl_set_kernel_args or "
               "dt_opencl_enqueue_kernel_2d_with_args must be wrapped with"
               " CLARG or CLLOCAL\n");
      err = CL_INVALID_KERNEL_ARGS;
      break;
    }

    size_t size = va_arg(ap, size_t);
    if(size == SIZE_MAX) break;

    void *ptr = va_arg(ap, void *);

    err = _opencl_set_kernel_arg(dev, kernel, num++, size, ptr);
  } while(err == CL_SUCCESS);

  return err;
}

int dt_opencl_set_kernel_args_internal(const int dev,
                                       const int kernel,
                                       const int num, ...)
{
  va_list ap;
  va_start(ap, num);
  const cl_int err = _opencl_set_kernel_args(dev, kernel, num, ap);
  va_end(ap);
  return err;
}

int dt_opencl_enqueue_kernel_2d(const int dev,
                                const int kernel,
                                const size_t *sizes)
{
  return dt_opencl_enqueue_kernel_2d_with_local(dev, kernel, sizes, NULL);
}

/** launch kernel with specified dimension and defined local size! */
int dt_opencl_enqueue_kernel_ndim_with_local(const int dev,
                                             const int kernel,
                                             const size_t *sizes,
                                             const size_t *local,
                                             const int dimensions)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!_cldev_running(dev)) return DT_OPENCL_NODEVICE;
  if(kernel < 0 || kernel >= DT_OPENCL_MAX_KERNELS) return CL_INVALID_KERNEL;

  char buf[256] = { 0 };
  if(darktable.unmuted & DT_DEBUG_OPENCL)
    (cl->dlocl->symbols->dt_clGetKernelInfo)(cl->dev[dev].kernel[kernel],
                                             CL_KERNEL_FUNCTION_NAME, sizeof(buf), buf, NULL);
  cl_event *eventp = _opencl_events_get_slot(dev, buf);

  // do we have to pass the 1 for dimension greater than dimensions ?
  // it seems not to be necessary but we always did that until now
  // const size_t nsizes[3] = { sizes[0], dimensions > 1 ? sizes[1]: 1, dimensions > 2 ? sizes[2]: 1};
  cl_int err = (cl->dlocl->symbols->dt_clEnqueueNDRangeKernel)(cl->dev[dev].cmd_queue,
                                                               cl->dev[dev].kernel[kernel],
                                                               dimensions,
                                                               NULL,  // global_work_offset
                                                               sizes, // global_work_size
                                                               local, // local_work_size, maybe NULL
                                                               0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_enqueue_kernel_%id%s] kernel `%s' (%i) on device '%s' id=%d: %s",
              dimensions, local ? "_with_local" : "",
              cl->name_saved[kernel], kernel, cl->dev[dev].fullname, dev, cl_errstr(err));
  return err;
}

int dt_opencl_enqueue_kernel_2d_with_local(const int dev,
                                           const int kernel,
                                           const size_t *sizes,
                                           const size_t *local)
{
  return dt_opencl_enqueue_kernel_ndim_with_local(dev, kernel, sizes, local, 2);
}

int dt_opencl_enqueue_kernel_2d_args_internal(const int dev,
                                              const int kernel,
                                              const size_t w,
                                              const size_t h, ...)
{
  va_list ap;
  va_start(ap, h);
  const cl_int err = _opencl_set_kernel_args(dev, kernel, 0, ap);
  va_end(ap);
  if(err != CL_SUCCESS)
  {
    dt_opencl_t *cl = darktable.opencl;
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_enqueue_kernel_2d_args_internal] kernel `%s' (%i) on device '%s' id=%d: %s",
              cl->name_saved[kernel], kernel, cl->dev[dev].fullname, dev, cl_errstr(err));
    return err;
  }
  const size_t sizes[2] = { ROUNDUPDWD(w, dev), ROUNDUPDHT(h, dev) };

  return dt_opencl_enqueue_kernel_2d_with_local(dev, kernel, sizes, NULL);
}

int dt_opencl_enqueue_kernel_2d_local_args_internal(const int dev,
                                                    const int kernel,
                                                    const size_t *sizes,
                                                    const size_t *local, ...)
{
  va_list ap;
  va_start(ap, local);
  const cl_int err = _opencl_set_kernel_args(dev, kernel, 0, ap);
  va_end(ap);
  if(err != CL_SUCCESS)
  {
    dt_opencl_t *cl = darktable.opencl;
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_enqueue_kernel_2d_local_args_internal] kernel `%s' (%i) on device '%s' id=%d: %s",
              cl->name_saved[kernel], kernel, cl->dev[dev].fullname, dev, cl_errstr(err));
    return err;
  }
  return dt_opencl_enqueue_kernel_2d_with_local(dev, kernel, sizes, local);
}

int dt_opencl_enqueue_kernel_1d_args_internal(const int dev,
                                              const int kernel,
                                              const size_t x,
                                              ...)
{
  va_list ap;
  va_start(ap, x);
  const cl_int err = _opencl_set_kernel_args(dev, kernel, 0, ap);
  va_end(ap);
  if(err != CL_SUCCESS)
  {
    dt_opencl_t *cl = darktable.opencl;
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_enqueue_kernel_1d_args_internal] kernel `%s' (%i) on device '%s' id=%d: %s",
              cl->name_saved[kernel], kernel, cl->dev[dev].fullname, dev, cl_errstr(err));
    return err;
  }
  const size_t sizes[1] = { ROUNDUPDWD(x, dev) };

  return dt_opencl_enqueue_kernel_ndim_with_local(dev, kernel, sizes, NULL, 1);
}

int dt_opencl_copy_image_to_host(const int devid,
                                  void *host,
                                  cl_mem image,
                                  const int width,
                                  const int height,
                                  const int bpp)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  const size_t region[2] = { width, height };
  // blocking.
  return dt_opencl_read_host_from_image_raw(devid, host, image, CLIMG_ORIGIN,
                                             region, (size_t)width * bpp, TRUE);
}

int dt_opencl_read_host_from_image_raw(const int devid,
                                        void *host,
                                        cl_mem image,
                                        const size_t *origin,
                                        const size_t *region,
                                        const int rowpitch,
                                        const gboolean blocking)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  cl_int err = CL_SUCCESS;
  gboolean workaround = FALSE;
  void *staging = NULL;
  size_t staging_pitch = 0;
  size_t host_pitch = 0;
  size_t row_bytes = 0;
  size_t element_size = 0;
  size_t width = 0, height = 0;
  const size_t org[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, 0 };
  const size_t reg[3] = { region ? region[0] : 0, region ? region[1] : 0, 1 };

  if(!host || !region || rowpitch < 0)
  {
    err = CL_INVALID_VALUE;
    goto end;
  }

  /** We want to avoid the costly workaround - we allocate/free a temporary host buffer
      and copy data per line - if not "required".
      So we guard this
      - for the "AMD Accelerated Parallel Processing" platform used by ROCm and old drivers by AMD.
      - and for reading from origin != 0/0
        Please note this is not matched by any reference/specs but something found from tests here
        and from old darktable issues.
  */
  const dt_opencl_device_t *dev = &darktable.opencl->dev[devid];
  const gboolean amd_runtime_guard = dev->vendor_id == DT_OPENCL_VENDOR_AMD
                                   && dev->platform
                                   && !strcmp(dev->platform, "AMD Accelerated Parallel Processing");
  const gboolean copy_guard = org[0] || org[1];
  /** Guard the safety workaround:
      - blocking mode: staging must complete before its storage is freed; retain the asynchronous path
      - the problematic vendor and platform
      - some copy guard
  */
  workaround = blocking && amd_runtime_guard && copy_guard;
  if(workaround)
  {
    err = (darktable.opencl->dlocl->symbols->dt_clGetImageInfo)
      (image, CL_IMAGE_WIDTH, sizeof(width), &width, NULL);
    if(err != CL_SUCCESS) goto end;
    err = (darktable.opencl->dlocl->symbols->dt_clGetImageInfo)
      (image, CL_IMAGE_HEIGHT, sizeof(height), &height, NULL);
    if(err != CL_SUCCESS) goto end;
    err = (darktable.opencl->dlocl->symbols->dt_clGetImageInfo)
      (image, CL_IMAGE_ELEMENT_SIZE, sizeof(element_size), &element_size, NULL);
    if(err != CL_SUCCESS) goto end;

    if(!width || !height || !element_size || !reg[0] || !reg[1]
       || org[0] >= width || org[1] >= height
       || reg[0] > width - org[0] || reg[1] > height - org[1]
       || width > SIZE_MAX / element_size)
    {
      err = CL_INVALID_VALUE;
      goto end;
    }

    staging_pitch = width * element_size;
    row_bytes = reg[0] * element_size;
    host_pitch = rowpitch ? (size_t)rowpitch : row_bytes;
    if(host_pitch < row_bytes
       || reg[1] - 1 > (SIZE_MAX - row_bytes) / host_pitch)
    {
      err = CL_INVALID_VALUE;
      goto end;
    }

    /* rocm/gfx1151 returned corrupt subregion data despite successful blocking reads;
       a contiguous full-image read followed by a host copy produced correct output
       opencl permits pixel-aligned host pointers and a row pitch >= the region row size;
       no documented extra alignment restriction explains this failure
       rocm's FindPinSize/readImage/pinHostMemory path in rocclr/device/rocm/rocblit.cpp
       pins row_pitch * height and rounds to 4 KiB, potentially beyond an offset host
       destination's allocation; whether this path caused the corruption is unconfirmed
       retain this workaround until origin, pitch and host alignment are independently
       tested in a standalone reproducer against the affected runtime */
    if(org[0] || org[1] || reg[0] != width || reg[1] != height || host_pitch != staging_pitch)
    {
      if(height > (SIZE_MAX - (DT_CACHELINE_BYTES - 1)) / staging_pitch)
      {
        err = CL_INVALID_VALUE;
        goto end;
      }
      staging = dt_alloc_aligned(staging_pitch * height);
      if(!staging)
      {
        err = DT_OPENCL_SYSMEM_ALLOCATION;
        goto end;
      }
    }
  }

  const size_t full_origin[3] = { 0, 0, 0 };
  const size_t full_region[3] = { width, height, 1 };
  cl_event *eventp = _opencl_events_get_slot(devid, "[Read Image (from device to host)]");

  err = (darktable.opencl->dlocl->symbols->dt_clEnqueueReadImage)
    (darktable.opencl->dev[devid].cmd_queue,
     image,
     blocking ? CL_TRUE : CL_FALSE,
     staging ? full_origin : org, staging ? full_region : reg,
     staging ? staging_pitch : (size_t)rowpitch,
     0, staging ? staging : host, 0, NULL, eventp);

  if(err == CL_SUCCESS && staging)
  {
    const char *src = (const char *)staging + org[1] * staging_pitch + org[0] * element_size;
    for(size_t y = 0; y < reg[1]; y++)
      memcpy((char *)host + y * host_pitch, src + y * staging_pitch, row_bytes);
  }

end:
  dt_free_align(staging);
  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[%sdt_opencl_read_host_from_image_raw] could not %sread cl_image org=%dx%d pitch=%d reg=%d/%d from device '%s' id=%d: %s",
             workaround ? "workaround " : "",
             blocking ? "blocking " : "",
             (int)org[0], (int)org[1], rowpitch, (int)reg[0], (int)reg[1],
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[%sdt_opencl_read_host_from_image_raw] %sread cl_image org=%dx%d pitch=%d reg=%d/%d from device '%s' id=%d",
             workaround ? "workaround " : "",
             blocking ? "blocking " : "",
             (int)org[0], (int)org[1], rowpitch, (int)reg[0], (int)reg[1],
             darktable.opencl->dev[devid].fullname, devid);

  return err;
}

int dt_opencl_write_host_to_image(const int devid,
                                   const void *host,
                                   cl_mem image,
                                   const int width,
                                   const int height,
                                   const int bpp)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  const size_t region[2] = { width, height };
  // blocking.
  return dt_opencl_write_host_to_image_raw(devid, host, image, CLIMG_ORIGIN,
                                            region, (size_t)width * bpp, TRUE);
}

int dt_opencl_write_host_to_image_raw(const int devid,
                                       const void *host,
                                       cl_mem image,
                                       const size_t *origin,
                                       const size_t *region,
                                       const int rowpitch,
                                       const gboolean blocking)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  const size_t org[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, 0 };
  const size_t reg[3] = { region[0], region[1], 1 };

  cl_event *eventp = _opencl_events_get_slot(devid, "[Write Image (from host to device)]");
  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueWriteImage)
    (darktable.opencl->dev[devid].cmd_queue,
     image, blocking ? CL_TRUE : CL_FALSE,
     org, reg, rowpitch, 0, host, 0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_write_host_to_image_raw] could not write image to device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[dt_opencl_write_host_to_image_raw] wrote image to device '%s' id=%d",
             darktable.opencl->dev[devid].fullname, devid);


  return err;
}

int dt_opencl_enqueue_copy_image(const int devid,
                                 const cl_mem src,
                                 cl_mem dst,
                                 const size_t *orig_src,
                                 const size_t *orig_dst,
                                 const size_t *region)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  const size_t osrc[3] = { orig_src ? orig_src[0] : 0, orig_src ? orig_src[1] : 0, 0 };
  const size_t odst[3] = { orig_dst ? orig_dst[0] : 0, orig_dst ? orig_dst[1] : 0, 0 };
  const size_t reg[3] = { region[0], region[1], 1 };

  cl_event *eventp = _opencl_events_get_slot(devid, "[Copy Image (on device)]");
  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueCopyImage)
    (darktable.opencl->dev[devid].cmd_queue, src, dst,
     osrc, odst, reg,
     0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl copy_image] could not copy image on device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl copy_image] copied image on device '%s' id=%d",
             darktable.opencl->dev[devid].fullname, devid);

  return err;
}

int dt_opencl_enqueue_copy_image_to_buffer(const int devid,
                                           const cl_mem src_image,
                                           cl_mem dst_buffer,
                                           const size_t *origin,
                                           const size_t *region,
                                           const size_t offset)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  const size_t org[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, 0 };
  const size_t reg[3] = { region[0], region[1], 1 };
  cl_event *eventp = _opencl_events_get_slot(devid, "[Copy Image to Buffer (on device)]");
  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueCopyImageToBuffer)
    (darktable.opencl->dev[devid].cmd_queue, src_image, dst_buffer,
     org, reg, offset, 0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl copy_image_to_buffer] could not copy image to buffer device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl copy_image_to_buffer] copied image to buffer device '%s' id=%d",
             darktable.opencl->dev[devid].fullname, devid);

  return err;
}

int dt_opencl_enqueue_copy_buffer_to_image(const int devid,
                                           const cl_mem src_buffer,
                                           cl_mem dst_image,
                                           const size_t offset,
                                           const size_t *origin,
                                           const size_t *region)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  const size_t org[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, 0 };
  const size_t reg[3] = { region[0], region[1], 1 };
  cl_event *eventp = _opencl_events_get_slot(devid, "[Copy Buffer to Image (on device)]");
  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueCopyBufferToImage)
    (darktable.opencl->dev[devid].cmd_queue, src_buffer, dst_image, offset,
     org, reg, 0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl copy_buffer_to_image] could not copy buffer to image on device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl copy_buffer_to_image] copied buffer to image on device '%s' id=%d",
             darktable.opencl->dev[devid].fullname, devid);

  return err;
}

int dt_opencl_enqueue_copy_buffer_to_buffer(const int devid,
                                            const cl_mem src_buffer,
                                            cl_mem dst_buffer,
                                            const size_t srcoffset,
                                            const size_t dstoffset,
                                            const size_t size)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  cl_event *eventp = _opencl_events_get_slot(devid, "[Copy Buffer to Buffer (on device)]");
  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueCopyBuffer)
    (darktable.opencl->dev[devid].cmd_queue,
     src_buffer, dst_buffer, srcoffset,
     dstoffset, size, 0, NULL, eventp);
  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl copy_buffer_to_buffer] could not copy buffer to buffer on device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl copy_buffer_to_buffer] copied buffer to buffer on device '%s' id=%d",
             darktable.opencl->dev[devid].fullname, devid);

  return err;
}

int dt_opencl_read_buffer_from_device(const int devid,
                                      void *host,
                                      cl_mem buffer,
                                      const size_t offset,
                                      const size_t size,
                                      const gboolean blocking)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  cl_event *eventp = _opencl_events_get_slot
    (devid, "[Read Buffer (from device to host)]");

  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueReadBuffer)
    (darktable.opencl->dev[devid].cmd_queue, buffer,
     blocking ? CL_TRUE : CL_FALSE,
     offset, size, host, 0, NULL, eventp);
  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl read_buffer_from_device] could not read buffer from device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl read_buffer_from_device] read buffer from device '%s' id=%d",
             darktable.opencl->dev[devid].fullname, devid);

  return err;
}

int dt_opencl_write_buffer_to_device(const int devid,
                                     void *host,
                                     cl_mem buffer,
                                     const size_t offset,
                                     const size_t size,
                                     const gboolean blocking)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  const dt_opencl_t *cl = darktable.opencl;
  if(cl->dev[devid].used_available < size)
  {
    dt_print(DT_DEBUG_OPENCL,
             "[opencl_copy_host_to_device_constant] did not allocate buffer on device '%s' id=%d because of dt limits",
             cl->dev[devid].fullname, devid);
    return CL_MEM_OBJECT_ALLOCATION_FAILURE;
  }

  cl_event *eventp = _opencl_events_get_slot(devid, "[Write Buffer (from host to device)]");

  const cl_int err = (cl->dlocl->symbols->dt_clEnqueueWriteBuffer)
    (cl->dev[devid].cmd_queue, buffer,
     blocking ? CL_TRUE : CL_FALSE,
     offset, size, host, 0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl write_buffer_to_device] could not write buffer to device '%s' id=%d: %s",
             cl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl write_buffer_to_device] wrote buffer to device '%s' id=%d",
             cl->dev[devid].fullname, devid);
  return err;
}

static inline void _opencl_release_mem_object(cl_mem mem)
{
  if(mem != NULL)
    (darktable.opencl->dlocl->symbols->dt_clReleaseMemObject)(mem);
}

void *dt_opencl_copy_host_to_device_constant(const int devid,
                                             const size_t size,
                                             void *host)
{
  if(!_cldev_running(devid))
    return NULL;

  const dt_opencl_t *cl = darktable.opencl;
  if(cl->dev[devid].used_available < size)
  {
    dt_print(DT_DEBUG_OPENCL,
             "[opencl_copy_host_to_device_constant] did not allocate buffer on device '%s' id=%d because of dt limits",
             cl->dev[devid].fullname, devid);
    return NULL;
  }

  const gboolean oversize = size > (cl->dev[devid].max_mem_constant / 8);
  const int mode = oversize ? CL_MEM_COPY_HOST_PTR : CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR;

  cl_int err = CL_SUCCESS;
  cl_mem buf = (cl->dlocl->symbols->dt_clCreateBuffer)(cl->dev[devid].context, mode, size, host, &err);

  if(err == CL_SUCCESS && buf != NULL && cl->migrate)
    err = _migrate_cl_mem(devid, buf, cl);

  if(err != CL_SUCCESS)
  {
    _opencl_release_mem_object(buf);
    buf = NULL;
    dt_print(DT_DEBUG_OPENCL,
             "[opencl %s_host_to_device_constant]"
             " could not allocate buffer on device '%s' id=%d: %s",
             cl->migrate ? "migrate" : "copy",
             cl->dev[devid].fullname, devid, cl_errstr(err));
  }
  else
    _opencl_memory_statistics(devid, buf, OPENCL_MEMORY_ADD);

  if(oversize)
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl %s_host_to_device_constant]"
             " fallback to non-const buffer on device '%s' id=%d",
             cl->migrate ? "migrate" : "copy",
             cl->dev[devid].fullname, devid);

  return buf;
}


static void *_opencl_copy_host_to_image_rowpitch(const int devid,
                                             void *host,
                                             const int width,
                                             const int height,
                                             const int bpp,
                                             const int rowpitch)
{
  if(!_cldev_running(devid))
    return NULL;

  const dt_opencl_t *cl = darktable.opencl;
  if(cl->dev[devid].max_image_width < width
      || cl->dev[devid].max_image_height < height
      || cl->dev[devid].used_available < (size_t)width * height * bpp)
  {
    dt_print(DT_DEBUG_OPENCL,
             "[opencl copy_host_to_device_rowpitch] did not allocate image on device '%s' id=%d because of dt limits",
             cl->dev[devid].fullname, devid);
    return NULL;
  }

  cl_int err = CL_SUCCESS;
  cl_image_format fmt;
  // guess pixel format from bytes per pixel
  if(bpp == 4 * sizeof(float))
    fmt = (cl_image_format){ CL_RGBA, CL_FLOAT };
  else if(bpp == 2 * sizeof(float))
    fmt = (cl_image_format){ CL_RG, CL_FLOAT };
  else if(bpp == sizeof(float))
    fmt = (cl_image_format){ CL_R, CL_FLOAT };
  else if(bpp == sizeof(uint16_t))
    fmt = (cl_image_format){ CL_R, CL_UNSIGNED_INT16 };
  else
    return NULL;

  cl_image_desc desc;
  memset(&desc, 0, sizeof(cl_image_desc));
  desc.image_type = CL_MEM_OBJECT_IMAGE2D;
  desc.image_width = width;
  desc.image_height = height;

  // allocate first and write separately: NVIDIA and Apple drivers upload
  // with CL_MEM_COPY_HOST_PTR at a half to a quarter of the speed of an
  // explicit blocking write
  cl_mem dev = (cl->dlocl->symbols->dt_clCreateImage)
    (cl->dev[devid].context, CL_MEM_READ_WRITE, &fmt, &desc, NULL, &err);

  if(err == CL_SUCCESS && dev != NULL)
  {
    const size_t region[2] = { width, height };
    err = dt_opencl_write_host_to_image_raw(devid, host, dev, CLIMG_ORIGIN, region,
                                             rowpitch ? rowpitch : width * bpp, TRUE);
  }

  if(err == CL_SUCCESS && dev != NULL && cl->migrate)
    err = _migrate_cl_mem(devid, dev, cl);

  if(err != CL_SUCCESS)
  {
    _opencl_release_mem_object(dev);
    dev = NULL;
    dt_print(DT_DEBUG_OPENCL,
             "[opencl %s_host_to_device] could not alloc/copy img buffer on device '%s' id=%d: %s",
             cl->migrate ? "migrate" : "copy",
             cl->dev[devid].fullname, devid, cl_errstr(err));
  }
  else
  {
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl %s_host_to_device] did alloc/copy img buffer on device '%s' id=%d",
             cl->migrate ? "migrate" : "copy",
             cl->dev[devid].fullname, devid);
    _opencl_memory_statistics(devid, dev, OPENCL_MEMORY_ADD);
  }

  return dev;
}

void *dt_opencl_copy_host_to_image(const int devid,
                                    void *host,
                                    const int width,
                                    const int height,
                                    const int bpp)
{
  return _opencl_copy_host_to_image_rowpitch(devid, host, width, height, bpp, 0);
}

void dt_opencl_release_mem_object(cl_mem mem)
{
  if(!darktable.opencl->inited)
    return;

  // the OpenCL specs are not absolutely clear if
  // clReleaseMemObject(NULL) is a no-op. we take care of the case in
  // a centralized way at this place
  if(mem == NULL)
    return;

  _opencl_memory_statistics(DT_DEVICE_CPU, mem, OPENCL_MEMORY_SUB);
  _opencl_release_mem_object(mem);
}

void *dt_opencl_map_buffer(const int devid,
                           cl_mem buffer,
                           const gboolean blocking,
                           const int flags,
                           const size_t offset,
                           const size_t size)
{
  if(!_cldev_running(devid))
    return NULL;

  cl_int err = CL_SUCCESS;
  void *ptr;
  cl_event *eventp = _opencl_events_get_slot(devid, "[Map Buffer]");
  ptr = (darktable.opencl->dlocl->symbols->dt_clEnqueueMapBuffer)
    (darktable.opencl->dev[devid].cmd_queue, buffer,
     blocking ? CL_TRUE : CL_FALSE,
     flags, offset, size, 0, NULL, eventp, &err);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl map buffer] could not map buffer to device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl map buffer] mapped buffer to device '%s' id=%d",
             darktable.opencl->dev[devid].fullname, devid);

  return ptr;
}

int dt_opencl_unmap_mem_object(const int devid,
                               cl_mem mem_object,
                               void *mapped_ptr)
{
  if(!darktable.opencl->inited)
    return DT_OPENCL_NODEVICE;

  cl_event *eventp = _opencl_events_get_slot(devid, "[Unmap Mem Object]");
  cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueUnmapMemObject)
    (darktable.opencl->dev[devid].cmd_queue, mem_object, mapped_ptr, 0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[opencl unmap mem object] could not unmap mem object from device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  else
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
             "[opencl unmap mem object] unmapped mem object from device '%s' id=%d",
             darktable.opencl->dev[devid].fullname, devid);
  return err;
}

int dt_opencl_fill_buffer(const int devid,
                          cl_mem buffer,
                          const size_t pts,
                          const size_t ch,
                          const float val)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;
  if(ch < 1 || ch > 4)
    return DT_OPENCL_PROCESS_CL;

  cl_event *eventp = _opencl_events_get_slot(devid, "[Fill Float Buffer]");
  const float filler[4] = { val, val, val, val };
  const size_t psize = sizeof(float) * ch;

  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueFillBuffer)
    (darktable.opencl->dev[devid].cmd_queue, buffer,
      &filler, psize, 0, pts * psize, 0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_fill_float%i_buffer] could not fill buffer on device '%s' id=%d: %s",
             (int)ch, darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  return err;
}

int dt_opencl_fill_image(const int devid,
                         cl_mem image,
                         const size_t *origin,
                         const size_t *region,
                         const float val)
{
  if(!_cldev_running(devid))
    return DT_OPENCL_NODEVICE;

  cl_event *eventp = _opencl_events_get_slot(devid, "[Fill Image]");
  const float filler[4] = { val, val, val, val };

  const size_t org[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, 0 };
  const size_t reg[3] = { region[0], region[1], 1 };

  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clEnqueueFillImage)
    (darktable.opencl->dev[devid].cmd_queue, image, filler,
      org, reg, 0, NULL, eventp);

  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_fill_image] could not fill image on device '%s' id=%d: %s",
             darktable.opencl->dev[devid].fullname, devid, cl_errstr(err));
  return err;
}

void *dt_opencl_alloc_device(const int devid,
                             const int width,
                             const int height,
                             const int bpp)
{
  if(!_cldev_running(devid))
    return NULL;

  const dt_opencl_t *cl = darktable.opencl;
  if(cl->dev[devid].max_image_width < width
      || cl->dev[devid].max_image_height < height
      || cl->dev[devid].used_available < (size_t)width * height * bpp)
  {
    dt_print(DT_DEBUG_OPENCL,
             "[opencl alloc_device] could not allocate image on device '%s' id=%d",
             cl->dev[devid].fullname, devid);
    return NULL;
  }

  cl_int err = CL_SUCCESS;
  cl_image_format fmt;
  // guess pixel format from bytes per pixel
  if(bpp == 4 * sizeof(float))
    fmt = (cl_image_format){ CL_RGBA, CL_FLOAT };
  else if(bpp == 2 * sizeof(float))
    fmt = (cl_image_format){ CL_RG, CL_FLOAT };
  else if(bpp == sizeof(float))
    fmt = (cl_image_format){ CL_R, CL_FLOAT };
  else if(bpp == sizeof(uint16_t))
    fmt = (cl_image_format){ CL_R, CL_UNSIGNED_INT16 };
  else if(bpp == sizeof(uint8_t))
    fmt = (cl_image_format){ CL_R, CL_UNSIGNED_INT8 };
  else
  {
    dt_print(DT_DEBUG_OPENCL,
             "[opencl alloc_device] could not alloc image on device '%s' id=%d because of unknon bpp=%d format",
             cl->dev[devid].fullname, devid, bpp);
    return NULL;
  }

  cl_image_desc desc;
  memset(&desc, 0, sizeof(cl_image_desc));
  desc.image_type = CL_MEM_OBJECT_IMAGE2D;
  desc.image_width = width;
  desc.image_height = height;

  cl_mem dev = (cl->dlocl->symbols->dt_clCreateImage)
    (cl->dev[devid].context, CL_MEM_READ_WRITE, &fmt, &desc, NULL, &err);

  if(err == CL_SUCCESS && dev != NULL && cl->migrate)
    err = _migrate_cl_mem(devid, dev, cl);

  if(err != CL_SUCCESS)
  {
    _opencl_release_mem_object(dev);
    dev = NULL;
    dt_print(DT_DEBUG_OPENCL,
             "[opencl %s device] could not alloc image on device '%s' id=%d: %s",
             cl->migrate ? "migrate" : "alloc",
             cl->dev[devid].fullname, devid, cl_errstr(err));
  }
  else
    _opencl_memory_statistics(devid, dev, OPENCL_MEMORY_ADD);

  return dev;
}

void *dt_opencl_alloc_device_buffer(const int devid,
                                    const size_t size)
{
  if(!_cldev_running(devid))
    return NULL;

  dt_opencl_t *cl = darktable.opencl;
  if(cl->dev[devid].used_available < size)
  {
    dt_print(DT_DEBUG_OPENCL,
             "[opencl alloc_device_buffer] did not allocate cl buffer on device '%s' id=%d because of dt limits",
             cl->dev[devid].fullname, devid);
    return NULL;
  }

  cl_int err = CL_SUCCESS;

  cl_mem buf = (cl->dlocl->symbols->dt_clCreateBuffer)(cl->dev[devid].context, CL_MEM_READ_WRITE, size, NULL, &err);
  if(err == CL_SUCCESS && buf != NULL && cl->migrate)
    err = _migrate_cl_mem(devid, buf, cl);

  if(err != CL_SUCCESS)
  {
    _opencl_release_mem_object(buf);
    buf = NULL;
    dt_print(DT_DEBUG_OPENCL,
             "[opencl alloc_device_buffer%s] could not allocate cl buffer on device '%s' id=%d: %s",
             cl->migrate ? "_migrate" : "", cl->dev[devid].fullname, devid, cl_errstr(err));
  }
  else
    _opencl_memory_statistics(devid, buf, OPENCL_MEMORY_ADD);
  return buf;
}

void *dt_opencl_alloc_device_buffer_with_flags(const int devid,
                                               const size_t size,
                                               const int flags)
{
  if(!_cldev_running(devid))
    return NULL;

  dt_opencl_t *cl = darktable.opencl;
  if(cl->dev[devid].used_available < size)
  {
    dt_print(DT_DEBUG_OPENCL,
             "[opencl alloc_device_buffer] did not allocate cl buffer on device '%s' id=%d because of dt limits",
             cl->dev[devid].fullname, devid);
    return NULL;
  }

  cl_int err = CL_SUCCESS;

  cl_mem buf = (cl->dlocl->symbols->dt_clCreateBuffer)(cl->dev[devid].context, flags, size, NULL, &err);
  if(err == CL_SUCCESS && buf != NULL && cl->migrate)
    err = _migrate_cl_mem(devid, buf, cl);

  if(err != CL_SUCCESS)
  {
    _opencl_release_mem_object(buf);
    buf = NULL;
    dt_print(DT_DEBUG_OPENCL,
             "[opencl %s_device_buffer_with_flags] could not allocate cl buffer on device '%s' id=%d: %s",
             cl->migrate ? "migrate" : "alloc", cl->dev[devid].fullname, devid, cl_errstr(err));
  }
  else
    _opencl_memory_statistics(devid, buf, OPENCL_MEMORY_ADD);

  return buf;
}

size_t dt_opencl_get_mem_object_size(const cl_mem mem)
{
  size_t size;
  if(mem == NULL) return 0;

  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clGetMemObjectInfo)
    (mem, CL_MEM_SIZE, sizeof(size), &size, NULL);

  return (err == CL_SUCCESS) ? size : 0;
}

static int _opencl_get_mem_context_id(const cl_mem mem)
{
  cl_context context;
  if(mem == NULL) return DT_DEVICE_NONE;

  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clGetMemObjectInfo)
    (mem, CL_MEM_CONTEXT, sizeof(context), &context, NULL);
  if(err != CL_SUCCESS)
    return DT_DEVICE_NONE;

  for(int devid = 0; devid < darktable.opencl->num_devs; devid++)
  {
    if(darktable.opencl->dev[devid].context == context)
      return devid;
  }

  return DT_DEVICE_NONE;
}

int dt_opencl_get_image_width(const cl_mem mem)
{
  size_t size;
  if(mem == NULL) return 0;

  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clGetImageInfo)
    (mem, CL_IMAGE_WIDTH, sizeof(size), &size, NULL);
  if(size > INT_MAX) size = 0;

  return (err == CL_SUCCESS) ? (int)size : 0;
}

int dt_opencl_get_image_height(const cl_mem mem)
{
  size_t size;
  if(mem == NULL) return 0;

  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clGetImageInfo)
    (mem, CL_IMAGE_HEIGHT, sizeof(size), &size, NULL);
  if(size > INT_MAX) size = 0;

  return (err == CL_SUCCESS) ? (int)size : 0;
}

int dt_opencl_get_image_element_size(const cl_mem mem)
{
  size_t size;
  if(mem == NULL) return 0;

  const cl_int err = (darktable.opencl->dlocl->symbols->dt_clGetImageInfo)
    (mem, CL_IMAGE_ELEMENT_SIZE, sizeof(size), &size, NULL);
  if(size > INT_MAX) size = 0;

  return (err == CL_SUCCESS) ? (int)size : 0;
}

void *dt_opencl_duplicate_image(const int devid, const cl_mem src)
{
  const int width = dt_opencl_get_image_width(src);
  const int height = dt_opencl_get_image_height(src);
  const int el = dt_opencl_get_image_element_size(src);
  if(width < 1 || height < 1 || el < sizeof(uint16_t))
    return NULL;

  cl_mem new = dt_opencl_alloc_device(devid, width, height, el);
  if(new == NULL) return NULL;

  const size_t region[2] = { width, height };
  const cl_int err = dt_opencl_enqueue_copy_image(devid, src, new, CLIMG_ORIGIN, CLIMG_ORIGIN, region);
  if(err != CL_SUCCESS)
  {
    dt_opencl_release_mem_object(new);
    new = NULL;
  }
  return new;
}

void dt_opencl_dump_pipe_pfm(const char* mod,
                             const int devid,
                             const cl_mem img,
                             const gboolean input,
                             const char *pipe)
{
  if(!_cldev_running(devid))
    return;

  const int width = dt_opencl_get_image_width(img);
  const int height = dt_opencl_get_image_height(img);
  const int element_size = dt_opencl_get_image_element_size(img);
  float *data = dt_alloc_aligned((size_t)width * height * element_size);
  if(data)
  {
    if(dt_opencl_copy_image_to_host(devid, data, img, width, height, element_size) == CL_SUCCESS)
      dt_dump_pfm_file(pipe, data, width, height, element_size, mod,
                       "[dt_opencl_dump_pipe_pfm]", input, !input, FALSE);

    dt_free_align(data);
  }
}

static void _opencl_memory_statistics(int devid,
                                      const cl_mem mem,
                                      const dt_opencl_memory_t action)
{
  if(!((darktable.unmuted & DT_DEBUG_MEMORY) && (darktable.unmuted & DT_DEBUG_OPENCL)))
    return;

  if(!mem)
    return;

  if(devid <= DT_DEVICE_CPU)
    devid = _opencl_get_mem_context_id(mem);

  if(devid <= DT_DEVICE_CPU)
    return;

  dt_opencl_t *cl = darktable.opencl;

  if(action == OPENCL_MEMORY_ADD)
    cl->dev[devid].memory_in_use += dt_opencl_get_mem_object_size(mem);
  else
    cl->dev[devid].memory_in_use -= dt_opencl_get_mem_object_size(mem);

  cl->dev[devid].peak_memory = MAX(cl->dev[devid].peak_memory, cl->dev[devid].memory_in_use);

  if(darktable.unmuted & DT_DEBUG_MEMORY)
    dt_print(DT_DEBUG_OPENCL,"[opencl memory] device '%s' id=%d: %zu MB in use, %zu MB available GPU mem of %zu MB",
             cl->dev[devid].fullname, devid,
             (size_t)cl->dev[devid].memory_in_use / DT_MEGA,
             (size_t)cl->dev[devid].used_available / DT_MEGA,
             (size_t)cl->dev[devid].max_global_mem / DT_MEGA);

  if(cl->dev[devid].memory_in_use > darktable.opencl->dev[devid].used_available)
    dt_print(DT_DEBUG_OPENCL | DT_DEBUG_MEMORY,
                 "[opencl memory] Warning, device '%s' id=%d used %zuMB, available are %zuMB",
                 cl->dev[devid].fullname, devid,
                 (size_t)cl->dev[devid].memory_in_use / DT_MEGA,
                 (size_t)cl->dev[devid].used_available / DT_MEGA);
}

cl_ulong dt_opencl_get_device_available(const int devid)
{
  if(!darktable.opencl->inited || devid <= DT_DEVICE_CPU) return 0;
  return darktable.opencl->dev[devid].used_available;
}

/* result for fitting the OpenCL device returns
    DT_OPENCL_NO_TILING: image data can be fully processed in available cl_mem
    DT_OPENCL_FAST_TILING: image data vs available cl_mem ratio is not bad so we
        can do pixelpipe internal tiling keep in&out cl_mem and just copy cl_mem parts.
    DT_OPENCL_TILING: We must do classical OpenCL tiling going the hard & slow way
        via host <-> device transfers either because
      - the device supported image dimension is smaller than
        the processed image
      - the maximum supported size of an image/buffer is smaller
        than the processed image
      - the "not bad ratio" test for DT_OPENCL_FAST_TILING failed.
    DT_OPENCL_FALLBACK: We can't - or don't want - to process this
        via OpenCL tiling requesting a fallback to CPU.
*/
dt_opencl_tilemode_t dt_opencl_image_fits_device(const int devid,
                                                 const int width,
                                                 const int height,
                                                 const int32_t ibpp,
                                                 const int32_t obpp,
                                                 const float factor,
                                                 const float cpu_factor,
                                                 const size_t overhead,
                                                 const int overlap)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!_cldev_running(devid)) return DT_OPENCL_TILING;

  const int64_t iplane = (int64_t)width * height * ibpp;
  const int64_t oplane = (int64_t)width * height * obpp;
  const int64_t avail = cl->dev[devid].used_available;

  // total amount of used cl_mem as requested by module tiling code
  const int64_t tiling_total = sizeof(float) * 4 * width * height * factor + overhead;

  const gboolean miss_minimal = avail < (iplane + oplane);
  const gboolean total_fit = avail > tiling_total;

  // how much is available for each fast tile
  const int64_t tilemem = avail - overhead - iplane - oplane;
  const int64_t perline = (ibpp + obpp) * width * factor;
  const int64_t tlines = tilemem / perline;
  const int64_t vlines = tlines - 2*overlap;

  /** Avoid OpenCL overtiling and possibly do a fallback to CPU.
        - For now we only look at the ratio of lines on the OpenCL device
          and ignore a possible payload compared with CPU.
          That would be very tricky as performance ratio depends on the
          device data transfer speed, it's number crunching performance
          and module specifics.
          If we do so, we can expect a performance gain of at least 4-fold
          for GPU bound processing.
  */
  const int64_t N_tlines = (avail - overhead) / perline;
  const int64_t N_vlines = N_tlines - 2*overlap;
  const gboolean bad_bet = N_vlines < (N_tlines / 20);
  if(bad_bet)
    return DT_OPENCL_FALLBACK;

  dt_print(DT_DEBUG_TILING | DT_DEBUG_VERBOSE,
    "test cl tiling: dim=%dx%d, avail=%dMB overhead=%zuMB factor=%.3f tmem=%dMB perline=%dkB tlines=%d vlines=%d",
    width, height, (int)(avail/DT_MEGA), overhead, factor, (int)(tilemem/DT_MEGA), (int)(perline/1024), (int)tlines, (int)vlines);

  // always tile as processed image is larger than what device or dt are providing
  if(miss_minimal || tilemem < DT_MEGA)
    return DT_OPENCL_TILING;

  // available cl_mem allows processing whole image in one bunch
  if(total_fit)
    return cl->fast_tiling ? DT_OPENCL_FAST_TILING : DT_OPENCL_NO_TILING;

  // fast internal OpenCL tiling possible and with a good bet on performance?
  const gboolean good_bet = vlines > (tlines / 5);
  return good_bet && !cl->no_fast_tiling ? DT_OPENCL_FAST_TILING : DT_OPENCL_TILING;
}

/** round size to a multiple of the value given in the device specifig
 * config parameter clroundup_wd/ht */
int dt_opencl_dev_roundup_width(const int size,
                                const int devid)
{
  if(_cldev_running(devid))
  {
    const int roundup = darktable.opencl->dev[devid].clroundup_wd;
    return (size % roundup == 0 ? size : (size / roundup + 1) * roundup);
  }
  else
    return 0;
}

int dt_opencl_dev_roundup_height(const int size,
                                 const int devid)
{
  if(_cldev_running(devid))
  {
    const int roundup = darktable.opencl->dev[devid].clroundup_ht;
    return (size % roundup == 0 ? size : (size / roundup + 1) * roundup);
  }
  else
    return 0;
}

/** check if opencl is enabled */
gboolean dt_opencl_is_enabled(void)
{
  return darktable.opencl->inited && darktable.opencl->enabled;
}

/** runtime check for cl system running */
gboolean dt_opencl_running(void)
{
  return _cl_running();
}

/** runtime check for cl system running in fast mode */
gboolean dt_opencl_running_fast(void)
{
  return _cl_running() ? darktable.opencl->fastcl : FALSE;
}

gboolean dt_opencl_device_conf_enabled(const char *cname)
{
  gchar *key = g_strdup_printf("%s%s", DT_CLDEVICE_HEAD, cname);
  const gboolean enabled = !dt_conf_key_not_empty(key)
                           || !strstr(dt_conf_get_string_const(key), "device:off");
  g_free(key);
  return enabled;
}

void dt_opencl_device_conf_set_enabled(const char *cname,
                                       const gboolean enabled)
{
  gchar *key = g_strdup_printf("%s%s", DT_CLDEVICE_HEAD, cname);
  if(dt_conf_key_not_empty(key))
  {
    // only the device:on/off token changes, the other settings are kept
    gchar **tokens = g_strsplit(dt_conf_get_string_const(key), " ", -1);
    for(gchar **t = tokens; *t; t++)
    {
      if(g_str_has_prefix(*t, "device:"))
      {
        g_free(*t);
        *t = g_strdup(enabled ? "device:on" : "device:off");
      }
    }
    gchar *dat = g_strjoinv(" ", tokens);
    dt_conf_set_string(key, dat);
    g_free(dat);
    g_strfreev(tokens);
  }
  g_free(key);
}

int dt_opencl_get_device_headroom(const int devid)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid < 0 || devid >= cl->num_devs) return 0;
  return cl->dev[devid].headroom;
}

void dt_opencl_set_device_headroom(const int devid,
                                   const int headroom)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid < 0 || devid >= cl->num_devs) return;
  cl->dev[devid].headroom = headroom;
  _opencl_write_device_config(devid);
  dt_opencl_update_settings();
}

/** update enabled flag and profile with value from preferences */
void dt_opencl_update_settings(void)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl) return;
  if(!cl->inited) return;

  cl->enabled = dt_conf_get_bool("opencl");
  cl->stopped = FALSE;
  cl->error_count = 0;

  dt_opencl_scheduling_profile_t profile = _opencl_get_scheduling_profile();
  _opencl_apply_scheduling_profile(profile);
  const char *pstr = dt_conf_get_string_const("opencl_scheduling_profile");
  dt_print(DT_DEBUG_OPENCL | DT_DEBUG_VERBOSE,
           "[opencl_update_settings] scheduling profile set to %s", pstr);

  dt_sys_resources_t *res = &darktable.dtresources;
  /* If we have cl devices with unified memery we should not use that part
     for general dt use.
     As that part might change with a different resource level we have to
     fix that whenever that changes.
  */
  res->cl_uni_memory = 0;
  const int level = res->level;
  const gboolean tunehead = cl->num_devs > 1
                          && level >= 0
                          && !dt_gimpmode()
                          && dt_conf_get_bool("opencl_tune_headroom");

  for(int i = 0; i < cl->num_devs; i++)
  {
    cl->dev[i].tunehead = tunehead;
    if(level < 0)
    {
      cl->dev[i].used_available = res->refresource[4*(-level-1) + 3] * DT_MEGA;
    }
    else
    {
      const size_t allmem = cl->dev[i].max_global_mem;
      const size_t lowmem = 256ul * DT_MEGA;
      const size_t dhead = DT_OPENCL_DEFAULT_HEADROOM * DT_MEGA;
      if(cl->dev[i].tunehead)
      {
        const size_t headroom = cl->dev[i].headroom ? DT_MEGA * cl->dev[i].headroom : dhead;
        cl->dev[i].used_available = allmem > headroom ? allmem - headroom : lowmem;
      }
      else
      {
        const size_t disposable = allmem > dhead ? allmem - dhead : 0;
        const int fraction = MIN(1024, res->fractions[4*res->level + 3]);
        cl->dev[i].used_available = MAX(lowmem, disposable / 1024ul * fraction);
      }
    }

    if(cl->dev[i].unified_memory)
    {
      cl->dev[i].used_available = MIN(cl->dev[i].used_available, res->total_memory * cl->dev[i].unified_fraction);
      res->cl_uni_memory += cl->dev[i].used_available;
    }
    dt_print_nts(DT_DEBUG_OPENCL,
         "   AVAILABLE MEM SIZE:       %zu MB%s\n",
              (size_t)(cl->dev[i].used_available / DT_MEGA),
              cl->dev[i].tunehead ? ", tuned" : "");
  }
  if(res->cl_uni_memory)
    dt_print_nts(DT_DEBUG_OPENCL,
         "   UNIFIED MEM SIZE:         %zu MB\n", (size_t)(res->cl_uni_memory / DT_MEGA));
}

/** read scheduling profile for config variables */
static dt_opencl_scheduling_profile_t _opencl_get_scheduling_profile(void)
{
  const char *pstr = dt_conf_get_string_const("opencl_scheduling_profile");
  if(!pstr) return OPENCL_PROFILE_DEFAULT;

  dt_opencl_scheduling_profile_t profile = OPENCL_PROFILE_DEFAULT;

  if(!strcmp(pstr, "multiple GPUs"))
    profile = OPENCL_PROFILE_MULTIPLE_GPUS;
  else if(!strcmp(pstr, "very fast GPU"))
    profile = OPENCL_PROFILE_VERYFAST_GPU;

  return profile;
}

/** set opencl specific synchronization timeout */
static void _opencl_set_synchronization_timeout(const int value)
{
  darktable.opencl->opencl_synchronization_timeout = value;
  dt_print_nts(DT_DEBUG_OPENCL,
               "[opencl_synchronization_timeout] synchronization timeout set to %d\n",
               value);
}

/** adjust opencl subsystem according to scheduling profile */
static void _opencl_apply_scheduling_profile(dt_opencl_scheduling_profile_t profile)
{
  dt_pthread_mutex_lock(&darktable.opencl->lock);
  darktable.opencl->scheduling_profile = profile;

  switch(profile)
  {
    case OPENCL_PROFILE_MULTIPLE_GPUS:
      _opencl_update_priorities("*/*/*/*/*");
      _opencl_set_synchronization_timeout(20);
      break;
    case OPENCL_PROFILE_VERYFAST_GPU:
      _opencl_update_priorities("+*/+*/+*/+*/+*");
      _opencl_set_synchronization_timeout(0);
      break;
    case OPENCL_PROFILE_DEFAULT:
    default:
      _opencl_update_priorities(dt_conf_get_string_const("opencl_device_priority"));
      _opencl_set_synchronization_timeout
        (dt_conf_get_int("pixelpipe_synchronization_timeout"));
      break;
  }
  dt_pthread_mutex_unlock(&darktable.opencl->lock);
}


/** the following eventlist functions assume that affected structures
 * are locked upstream */

/** get next free slot in eventlist (and manage size of eventlist) */
static cl_event *_opencl_events_get_slot(const int devid,
                                         const char *tag)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid <= DT_DEVICE_CPU) return NULL;
  if(!cl->dev[devid].use_events) return NULL;

  static const cl_event zeroevent[1]; // implicitly initialized to zero
  cl_event **eventlist = &(cl->dev[devid].eventlist);
  dt_opencl_eventtag_t **eventtags = &(cl->dev[devid].eventtags);
  int *numevents = &(cl->dev[devid].numevents);
  int *maxevents = &(cl->dev[devid].maxevents);
  int *eventsconsolidated = &(cl->dev[devid].eventsconsolidated);
  int *lostevents = &(cl->dev[devid].lostevents);
  int *totalevents = &(cl->dev[devid].totalevents);
  int *totallost = &(cl->dev[devid].totallost);
  int *maxeventslot = &(cl->dev[devid].maxeventslot);
  // if first time called: allocate initial buffers
  if(*eventlist == NULL)
  {
    int newevents = DT_OPENCL_EVENTS;
    *eventlist = calloc(newevents, sizeof(cl_event));
    *eventtags = calloc(newevents, sizeof(dt_opencl_eventtag_t));
    if(!*eventlist || !*eventtags)
    {
      free(*eventlist);
      free(*eventtags);
      *eventlist = NULL;
      *eventtags = NULL;
      dt_print(DT_DEBUG_OPENCL,
               "[opencl_events_get_slot] NO eventlist for device %i", devid);
      return NULL;
    }
    *maxevents = newevents;
  }

  // check if currently highest event slot was actually consumed. If not use it again
  if(*numevents > 0 && !memcmp((*eventlist) + *numevents - 1, zeroevent, sizeof(cl_event)))
  {
    (*lostevents)++;
    (*totallost)++;
    if(tag != NULL)
    {
      g_strlcpy((*eventtags)[*numevents - 1].tag, tag, DT_OPENCL_EVENTNAMELENGTH);
    }
    else
    {
      (*eventtags)[*numevents - 1].tag[0] = '\0';
    }

    (*totalevents)++;
    return (*eventlist) + *numevents - 1;
  }

  // check if we would exceed the number of available event
  // handles. In that case first flush existing handles
  if((*numevents - *eventsconsolidated + 1 > DT_OPENCL_EVENTS)
     || (*numevents == *maxevents))
    dt_opencl_events_flush(devid, FALSE);

  // if no more space left in eventlist: grow buffer
  if(*numevents == *maxevents)
  {
    int newevents = *maxevents + DT_OPENCL_EVENTS;
    cl_event *neweventlist = calloc(newevents, sizeof(cl_event));
    dt_opencl_eventtag_t *neweventtags = calloc(newevents, sizeof(dt_opencl_eventtag_t));
    if(!neweventlist || !neweventtags)
    {
      dt_print(DT_DEBUG_OPENCL,
               "[opencl_events_get_slot] NO new eventlist with size %i for device %i",
               newevents, devid);
      free(neweventlist);
      free(neweventtags);
      return NULL;
    }
    memcpy(neweventlist, *eventlist, sizeof(cl_event) * *maxevents);
    memcpy(neweventtags, *eventtags, sizeof(dt_opencl_eventtag_t) * *maxevents);
    free(*eventlist);
    free(*eventtags);
    *eventlist = neweventlist;
    *eventtags = neweventtags;
    *maxevents = newevents;
  }

  // init next event slot and return it
  (*numevents)++;
  memcpy((*eventlist) + *numevents - 1, zeroevent, sizeof(cl_event));
  if(tag != NULL)
  {
    g_strlcpy((*eventtags)[*numevents - 1].tag, tag, DT_OPENCL_EVENTNAMELENGTH);
  }
  else
  {
    (*eventtags)[*numevents - 1].tag[0] = '\0';
  }

  (*totalevents)++;
  *maxeventslot = MAX(*maxeventslot, *numevents - 1);
  return (*eventlist) + *numevents - 1;
}

/** Note:
  a reserved event slot can hold an undefined NULL handle when it's enqueue failed
  as the event has not been initialized by the driver but get_slot has already
  counted the slot.
  Passing NULL to clWaitForEvents crashes some drivers and, on those that merely
  return an error would abort a batched wait and leave the valid events that follow
  un-waited-for before flush checks/releases them.
  This is more likely to happen on small systems with high clmem pressure as the
  driver keeps events on device memory and the OpenCL specs don't say a word about
  how many events are safe to use.
  So we always check for such NULL-events.
*/
void dt_opencl_events_reset(const int devid)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid <= DT_DEVICE_CPU) return;
  if(!cl->dev[devid].use_events) return;

  cl_event **eventlist = &(cl->dev[devid].eventlist);
  dt_opencl_eventtag_t **eventtags = &(cl->dev[devid].eventtags);
  int *numevents = &(cl->dev[devid].numevents);
  int *maxevents = &(cl->dev[devid].maxevents);
  int *eventsconsolidated = &(cl->dev[devid].eventsconsolidated);
  int *lostevents = &(cl->dev[devid].lostevents);
  cl_int *summary = &(cl->dev[devid].summary);

  if(*eventlist == NULL || *numevents == 0) return; // nothing to do

  static const cl_event zeroevent[1]; // implicitly initialized to zero
  // release all remaining events in eventlist, not to waste resources
  for(int k = *eventsconsolidated; k < *numevents; k++)
  {
    if(memcmp((*eventlist) + k, zeroevent, sizeof(cl_event)))
      (cl->dlocl->symbols->dt_clReleaseEvent)((*eventlist)[k]);
  }

  memset(*eventtags, 0, sizeof(dt_opencl_eventtag_t) * *maxevents);
  *numevents = 0;
  *eventsconsolidated = 0;
  *lostevents = 0;
  *summary = CL_COMPLETE;
  return;
}


/** Wait for events in eventlist to terminate -> this is a blocking
    synchronization point!  Does not flush eventlist. Side effect:
    might adjust numevents. */
static void _opencl_events_wait_for(const int devid)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid <= DT_DEVICE_CPU) return;
  if(!cl->dev[devid].use_events) return;

  static const cl_event zeroevent[1]; // implicitly initialized to zero
  cl_event **eventlist = &(cl->dev[devid].eventlist);
  int *numevents = &(cl->dev[devid].numevents);
  int *lostevents = &(cl->dev[devid].lostevents);
  int *totallost = &(cl->dev[devid].totallost);
  int *eventsconsolidated = &(cl->dev[devid].eventsconsolidated);

  if(*eventlist == NULL || *numevents == 0) return; // nothing to do

  // check if last event slot was actually used and correct numevents if needed
  if(!memcmp((*eventlist) + *numevents - 1, zeroevent, sizeof(cl_event)))
  {
    (*numevents)--;
    (*lostevents)++;
    (*totallost)++;
  }

  if(*numevents == *eventsconsolidated) return; // nothing to do

  assert(*numevents > *eventsconsolidated);

  /* now wait for all remaining events to terminate.
      As we want to ignore NULL events we can't wait for an event list
      but do that for every event.
      Principally this might never return in case of OpenCL blocking,
      could we implement a timeout?
  */
  for(int k = *eventsconsolidated; k < *numevents; k++)
  {
    if(!memcmp((*eventlist) + k, zeroevent, sizeof(cl_event)))
      continue; // NULL handle from a failed enqueue

    cl_int err = (cl->dlocl->symbols->dt_clWaitForEvents)(1, &((*eventlist)[k]));
    if((err != CL_SUCCESS) && (err != CL_INVALID_VALUE))
      dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_events_wait_for] reported %s for device %i",
              cl_errstr(err), devid);
  }
}

/** display OpenCL profiling information.
    If "aggregated" is TRUE, try to generate a summarized info for each kernel
*/
static void _opencl_events_profiling(const int devid,
                                     const gboolean aggregated)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid <= DT_DEVICE_CPU) return;
  if(!cl->dev[devid].use_events) return;

  cl_event **eventlist = &(cl->dev[devid].eventlist);
  dt_opencl_eventtag_t **eventtags = &(cl->dev[devid].eventtags);
  int *numevents = &(cl->dev[devid].numevents);
  int *eventsconsolidated = &(cl->dev[devid].eventsconsolidated);
  int *lostevents = &(cl->dev[devid].lostevents);

  if(*eventlist == NULL
     || *numevents == 0
     || *eventtags == NULL
     || *eventsconsolidated == 0)
    return; // nothing to do

  char **tags = malloc(sizeof(char *) * (*eventsconsolidated + 1));
  double *timings = malloc(sizeof(double) * (*eventsconsolidated + 1));
  int items = 1;
  tags[0] = "";
  timings[0] = 0.0;

  // get profiling info and arrange it
  for(int k = 0; k < *eventsconsolidated; k++)
  {
    // if aggregated is TRUE, try to sum up timings for multiple runs of each kernel
    if(aggregated)
    {
      // linear search: this is not efficient at all but acceptable given the limited number of events
      int tagfound = -1;
      for(int i = 0; i < items; i++)
      {
        if(!strncmp(tags[i], (*eventtags)[k].tag, DT_OPENCL_EVENTNAMELENGTH))
        {
          tagfound = i;
          break;
        }
      }

      if(tagfound >= 0) // tag was already detected before
      {
        // sum up timings
        timings[tagfound] += (*eventtags)[k].timelapsed * 1e-9;
      }
      else // tag is new
      {
        // make new entry
        items++;
        tags[items - 1] = (*eventtags)[k].tag;
        timings[items - 1] = (*eventtags)[k].timelapsed * 1e-9;
      }
    }

    else // no aggregated info wanted -> arrange event by event
    {
      items++;
      tags[items - 1] = (*eventtags)[k].tag;
      timings[items - 1] = (*eventtags)[k].timelapsed * 1e-9;
    }
  }

  // now display profiling info
  dt_print(DT_DEBUG_OPENCL,
           "[opencl_profiling] profiling device %d ('%s'):",
           devid, cl->dev[devid].fullname);

  double total = 0.0;
  for(int i = 1; i < items; i++)
  {
    dt_print(DT_DEBUG_OPENCL, "[opencl_profiling] spent %7.4f seconds in %s",
             fmax(0.0, timings[i]),
             tags[i][0] == '\0' ? "<?>" : tags[i]);
    total += timings[i];
  }
  // aggregated timing info for items without tag (if any)
  if(timings[0] > 0.0)
  {
    dt_print(DT_DEBUG_OPENCL, "[opencl_profiling] spent %7.4f seconds (unallocated)", timings[0]);
    total += timings[0];
  }

  dt_print(DT_DEBUG_OPENCL,
           "[opencl_profiling] spent %7.4f seconds totally in"
           " command queue (with %d event%s missing)",
           total, *lostevents, *lostevents == 1 ? "" : "s");
  free(timings);
  free(tags);
}

/** Wait for events in eventlist to terminate, check for return status
    and profiling info of events.  If "reset" is TRUE report summary
    info (would be CL_COMPLETE or last error code) and print profiling
    info if needed.  If "reset" is FALSE just store info (success
    value, profiling) from terminated events and release events for
    re-use by OpenCL driver. Ignore NULL events
*/
cl_int dt_opencl_events_flush(const int devid,
                              const gboolean reset)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid <= DT_DEVICE_CPU) return CL_SUCCESS;
  if(!cl->dev[devid].use_events) return CL_SUCCESS;

  cl_event **eventlist = &(cl->dev[devid].eventlist);
  dt_opencl_eventtag_t **eventtags = &(cl->dev[devid].eventtags);
  int *numevents = &(cl->dev[devid].numevents);
  int *eventsconsolidated = &(cl->dev[devid].eventsconsolidated);
  int *lostevents = &(cl->dev[devid].lostevents);
  int *totalsuccess = &(cl->dev[devid].totalsuccess);

  cl_int *summary = &(cl->dev[devid].summary);

  if(*eventlist == NULL || *numevents == 0)
    return CL_SUCCESS; // nothing to do, no news is good news

  // Wait for command queue to terminate (side effect: might adjust *numevents)
  _opencl_events_wait_for(devid);

  /* now check return status and profiling data of all newly terminated events,
      ignore zeroevents while doing so
  */
  static const cl_event zeroevent[1]; // implicitly initialized to zero
  for(int k = *eventsconsolidated; k < *numevents; k++)
  {
    // ignore zeroevents
    if(!memcmp((*eventlist) + k, zeroevent, sizeof(cl_event)))
    {
      (*lostevents)++;
      (*eventsconsolidated)++;
      continue;
    }

    cl_int err;
    char *tag = (*eventtags)[k].tag;
    cl_int *retval = &((*eventtags)[k].retval);

    // get return value of event
    err = (cl->dlocl->symbols->dt_clGetEventInfo)((*eventlist)[k],
                                                  CL_EVENT_COMMAND_EXECUTION_STATUS,
                                                  sizeof(cl_int), retval, NULL);
    if(err != CL_SUCCESS)
    {
      dt_print(DT_DEBUG_OPENCL,
               "[opencl_events_flush] could not get event info for '%s': %s",
               tag[0] == '\0' ? "<?>" : tag, cl_errstr(err));
    }
    else if(*retval != CL_COMPLETE)
    {
      dt_print(DT_DEBUG_OPENCL, "[opencl_events_flush] execution of '%s' %s: %d",
               tag[0] == '\0' ? "<?>" : tag,
               *retval == CL_COMPLETE ? "was successful" : "failed",
               *retval);
      *summary = *retval;
    }
    else
      (*totalsuccess)++;

    if((darktable.unmuted & DT_DEBUG_PERF)
       && err == CL_SUCCESS
       && *retval == CL_COMPLETE)
    {
      // get profiling info of event (only if darktable was called with '-d perf').
      // Initialize start/end so a driver that wrongly returns CL_SUCCESS without
      // populating the value cannot make us subtract garbage.
      cl_ulong start = 0;
      cl_ulong end = 0;
      cl_int errs = (cl->dlocl->symbols->dt_clGetEventProfilingInfo)(
          (*eventlist)[k], CL_PROFILING_COMMAND_START, sizeof(cl_ulong), &start, NULL);
      cl_int erre = (cl->dlocl->symbols->dt_clGetEventProfilingInfo)
        ((*eventlist)[k], CL_PROFILING_COMMAND_END,
         sizeof(cl_ulong), &end, NULL);
      if(errs == CL_SUCCESS && erre == CL_SUCCESS && end >= start)
      {
        (*eventtags)[k].timelapsed = end - start;
      }
      else
      {
        // Driver returned success but timestamps are missing/inverted, or the
        // profiling query itself failed. Surface this rather than silently
        // producing a huge underflowed duration.
        dt_print(DT_DEBUG_OPENCL,
                 "[opencl_events_flush] invalid profiling data for '%s' on device %d"
                 " (start=%" G_GUINT64_FORMAT ", end=%" G_GUINT64_FORMAT
                 ", errs=%s, erre=%s)",
                 tag[0] == '\0' ? "<?>" : tag, devid,
                 (guint64)start, (guint64)end,
                 cl_errstr(errs), cl_errstr(erre));
        (*eventtags)[k].timelapsed = 0;
        (*lostevents)++;
      }
    }
    else
      (*eventtags)[k].timelapsed = 0;

    // finally release event to be re-used by driver
    (cl->dlocl->symbols->dt_clReleaseEvent)((*eventlist)[k]);
    (*eventsconsolidated)++;
  }

  cl_int result = *summary;

  // do we want to get rid of all stored info?
  if(reset)
  {
    // output profiling info if wanted
    if(darktable.unmuted & DT_DEBUG_PERF) _opencl_events_profiling(devid, 1);

    // reset eventlist structures to empty state
    dt_opencl_events_reset(devid);
  }

  return (result == CL_COMPLETE) ? CL_SUCCESS : result;
}



static int _nextpow2(const int n)
{
  int k = 1;
  while(k < n)
    k <<= 1;
  return k;
}

// utility function to calculate optimal work group dimensions for a given kernel
// taking device specific restrictions and local memory limitations into account
// returns CL_SUCCESS or an error code
cl_int dt_opencl_local_buffer_opt(const int devid,
                                  const int kernel,
                                  dt_opencl_local_buffer_t *factors)
{
  dt_opencl_t *cl = darktable.opencl;
  if(!cl->inited || devid <= DT_DEVICE_CPU) return DT_OPENCL_NODEVICE;

  size_t maxsizes[3] = { 0 };     // the maximum dimensions for a work group
  size_t workgroupsize = 0;       // the maximum number of items in a work group
  unsigned long localmemsize = 0; // the maximum amount of local memory we can use
  size_t kernelworkgroupsize = 0; // the maximum amount of items in
                                  // work group for this kernel

  int *blocksizex = &factors->sizex;
  int *blocksizey = &factors->sizey;

  // initial values must be supplied in sizex and sizey.
  // we make sure that these are a power of 2 and lie within reasonable limits.
  *blocksizex = CLAMP(_nextpow2(*blocksizex), 1, 1 << 16);
  *blocksizey = CLAMP(_nextpow2(*blocksizey), 1, 1 << 16);

  if(dt_opencl_get_work_group_limits(devid, maxsizes, &workgroupsize, &localmemsize) == CL_SUCCESS
     && dt_opencl_get_kernel_work_group_size(devid, kernel, &kernelworkgroupsize) == CL_SUCCESS)
  {
    while(maxsizes[0] < *blocksizex
          || maxsizes[1] < *blocksizey
          || localmemsize < ((factors->xfactor * (*blocksizex) + factors->xoffset) *
                             (factors->yfactor * (*blocksizey) + factors->yoffset))
                            * factors->cellsize + factors->overhead
          || workgroupsize < (size_t)(*blocksizex) * (*blocksizey)
          || kernelworkgroupsize < (size_t)(*blocksizex) * (*blocksizey))
    {
      if(*blocksizex == 1 && *blocksizey == 1)
      {
        dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_local_buffer_opt] no valid resource limits for device %d", devid);
        return CL_INVALID_WORK_GROUP_SIZE;
      }

      if(*blocksizex > *blocksizey)
        *blocksizex >>= 1;
      else
        *blocksizey >>= 1;
    }
  }
  else
  {
    dt_print(DT_DEBUG_OPENCL,
             "[dt_opencl_local_buffer_opt] can not identify"
             " resource limits for device %d", devid);
    return CL_INVALID_WORK_GROUP_SIZE;
  }

  return CL_SUCCESS;
}

#endif

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
