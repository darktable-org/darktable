/*
    This file is part of darktable,
    Copyright (C) 2012-2025 darktable developers.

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

/**
 * TODO:
 *  - make --bpp work
 *  - add options for interpolator
 *  - make these settings work
 *  - ???
 *  - profit
 */

#include "common/collection.h"
#include "common/darktable.h"
#include "common/debug.h"
#include "common/exif.h"
#include "common/film.h"
#include "common/file_location.h"
#include "common/history.h"
#include "common/image.h"
#include "common/image_cache.h"
#include "common/mipmap_cache.h"
#include "common/points.h"
#include "control/conf.h"
#include "develop/imageop.h"
#include "imageio/imageio_common.h"
#include "imageio/imageio_jpeg.h"
#include "imageio/imageio_module.h"

#include <inttypes.h>
#include <libintl.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef __APPLE__
#include "osx/osx.h"
#endif

#ifdef _WIN32
#include "win/main_wrapper.h"
#endif

#define DT_MAX_STYLE_NAME_LENGTH 128

// Make sure it's OK to limit output extension length
#define DT_MAX_OUTPUT_EXT_LENGTH 5

static void usage(const char *progname)
{
fprintf(stderr, "darktable %s\n"
                "Copyright (C) 2012-%s Johannes Hanika and other contributors.\n"
                "\n"
                "<https://www.darktable.org>\n"
                "darktable is an open source photography workflow application and\n"
                "non-destructive raw developer for photographers.\n"
                "GNU GPL version 3 or later <https://gnu.org/licenses/gpl.html>\n"
                "This is free software: you are free to change and redistribute it.\n"
                "There is NO WARRANTY, to the extent permitted by law.\n\n"
                "Usage:\n"
                "\n"
                "  darktable-cli [IMAGE_FILE | IMAGE_FOLDER]\n"
                "                [XMP_FILE] DIR [OPTIONS]\n"
                "                [--core DARKTABLE_OPTIONS]\n"
                "\n"
                "Options:\n"
                "   --apply-custom-presets <0|1|false|true>, default: true\n"
                "                          disable for multiple instances\n"
                "   --bpp <bpp>, unsupported\n"
                "   --export_masks <0|1|false|true>, default: false\n"

                "   --height <max height> default: 0 = full resolution\n"
                "   --width <max width> default: 0 = full resolution\n"

                "   --hq <0|1|false|true> default: true\n"
                "   --upscale <0|1|false|true>, default: false\n"
                "   --style <style name>\n"
                "   --style-overwrite\n"
                "   --out-ext <extension>, default from output destination or '.jpg'\n"
                "                          if specified, takes preference over output\n"
                "                          use uhdr for Ultra HDR JPEG with a PQ or HLG profile\n"
                "   --import <file or dir> specify input file or dir, can be used'\n"
                "                          multiple times instead of input file\n"
                "   --library <path> read the history stack from library database\n"
                "                    instead of XMP sidecar files\n"
                "                    using ':memory:' for an empty in-memory library\n"
                "                    is useless for darktable cli export\n"
                "   --icc-type <type> specify icc type, default to NONE\n"
                "                     use --help icc-type for list of supported types\n"
                "   --icc-file <file> specify icc filename, default to NONE\n"
                "   --icc-intent <intent> specify icc intent, default to LAST\n"
                "                     use --help icc-intent for list of supported intents\n"
                "   --pq-peak <nits>  peak luminance of a PQ --icc-type, 203 to 10000,\n"
                "                     default 1000\n"
                "   --print-paths     print the resolved configdir, cachedir, tmpdir,\n"
                "                     datadir, moduledir, localedir and library paths\n"
                "                     for this install, then exit\n"
                "   --print-paths-as-flags  like --print-paths, printed as a single\n"
                "                     line of --flag value pairs\n"
                "   --verbose\n"
                "   -h, --help [option]\n"
                "   -v, --version\n",
                darktable_package_version,
                darktable_last_commit_year);

  // FS TODO: to add instructions for DARKTABLE_OPTIONS
}

static void icc_types()
{
  // TODO: Can this be automated to keep in sync with colorspaces.h?
  fprintf(stderr, "available ICC types:\n");
  fprintf(stderr, " NONE\n");
  fprintf(stderr, " FILE\n");
  fprintf(stderr, " SRGB\n");
  fprintf(stderr, " ADOBERGB\n");
  fprintf(stderr, " LIN_REC709\n");
  fprintf(stderr, " LIN_REC2020\n");
  fprintf(stderr, " SRGB_TRC_REC2020\n");
  fprintf(stderr, " XYZ\n");
  fprintf(stderr, " LAB\n");
  fprintf(stderr, " INFRARED\n");
  fprintf(stderr, " DISPLAY\n");
  fprintf(stderr, " EMBEDDED_ICC\n");
  fprintf(stderr, " EMBEDDED_MATRIX\n");
  fprintf(stderr, " STANDARD_MATRIX\n");
  fprintf(stderr, " ENHANCED_MATRIX\n");
  fprintf(stderr, " VENDOR_MATRIX\n");
  fprintf(stderr, " ALTERNATE_MATRIX\n");
  fprintf(stderr, " BRG\n");
  fprintf(stderr, " DISPLAY2\n");
  fprintf(stderr, " REC709\n");
  fprintf(stderr, " PROPHOTO_RGB\n");
  fprintf(stderr, " PQ_REC2020\n");
  fprintf(stderr, " HLG_REC2020\n");
  fprintf(stderr, " PQ_P3\n");
  fprintf(stderr, " HLG_P3\n");
  fprintf(stderr, " DISPLAY_P3\n");
}

#define ICC_FROM_STR(name) if(!strcmp(option, #name)) return DT_COLORSPACE_ ## name;
static dt_colorspaces_color_profile_type_t get_icc_type(const char* option)
{
  ICC_FROM_STR(NONE);
  ICC_FROM_STR(FILE);
  ICC_FROM_STR(SRGB);
  ICC_FROM_STR(ADOBERGB);
  ICC_FROM_STR(LIN_REC709);
  ICC_FROM_STR(LIN_REC2020);
  ICC_FROM_STR(SRGB_TRC_REC2020);
  ICC_FROM_STR(XYZ);
  ICC_FROM_STR(LAB);
  ICC_FROM_STR(INFRARED);
  ICC_FROM_STR(DISPLAY);
  ICC_FROM_STR(EMBEDDED_ICC);
  ICC_FROM_STR(EMBEDDED_MATRIX);
  ICC_FROM_STR(STANDARD_MATRIX);
  ICC_FROM_STR(ENHANCED_MATRIX);
  ICC_FROM_STR(VENDOR_MATRIX);
  ICC_FROM_STR(ALTERNATE_MATRIX);
  ICC_FROM_STR(BRG);
  ICC_FROM_STR(DISPLAY2);
  ICC_FROM_STR(REC709);
  ICC_FROM_STR(PROPHOTO_RGB);
  ICC_FROM_STR(PQ_REC2020);
  ICC_FROM_STR(HLG_REC2020);
  ICC_FROM_STR(PQ_P3);
  ICC_FROM_STR(HLG_P3);
  ICC_FROM_STR(DISPLAY_P3);
  return DT_COLORSPACE_LAST;
}
#undef ICC_FROM_STR

static void icc_intents()
{
  // TODO: Can this be automated to keep in sync with colorspaces.h?
  fprintf(stderr, "available ICC intents:\n");
  fprintf(stderr, " PERCEPTUAL\n");
  fprintf(stderr, " RELATIVE_COLORIMETRIC\n");
  fprintf(stderr, " SATURATION\n");
  fprintf(stderr, " ABSOLUTE_COLORIMETRIC\n");
}
#define ICC_INTENT_FROM_STR(name) if(!strcmp(option, #name)) return DT_INTENT_ ## name;
static dt_iop_color_intent_t get_icc_intent(const char* option)
{
  ICC_INTENT_FROM_STR(PERCEPTUAL);
  ICC_INTENT_FROM_STR(RELATIVE_COLORIMETRIC);
  ICC_INTENT_FROM_STR(SATURATION);
  ICC_INTENT_FROM_STR(ABSOLUTE_COLORIMETRIC);
  return DT_INTENT_LAST;
}
#undef ICC_INTENT_FROM_STR

static gboolean _inputs_have_xmp_sidecar(const GList* inputs)
{
  for(const GList *l = inputs; l; l = g_list_next(l))
  {
    char sidecar[PATH_MAX + 5];
    snprintf(sidecar, sizeof(sidecar), "%s.xmp", (const gchar *)l->data);
    if(!g_file_test(sidecar, G_FILE_TEST_EXISTS))
      return FALSE;
  }
  return inputs != NULL;
}

int main(int argc, char *arg[])
{
#ifdef __APPLE__
  dt_osx_prepare_environment();
#endif

  // get valid locale dir
  dt_loc_init(NULL, NULL, NULL, NULL, NULL, NULL);
  char localedir[PATH_MAX] = { 0 };
  dt_loc_get_localedir(localedir, sizeof(localedir));
  bindtextdomain(GETTEXT_PACKAGE, localedir);

  if(!gtk_parse_args(&argc, &arg)) exit(1);

  // parse command line arguments
  char *input_filename = NULL;
  char *xmp_filename = NULL;
  gchar *output_filename = NULL;
  gchar *output_ext = NULL;
  char *style = NULL;
  char *library = NULL;
  int file_counter = 0;
  int width = 0, height = 0, bpp = 0;
  gboolean verbose = FALSE, high_quality = TRUE, upscale = FALSE,
           style_overwrite = FALSE, custom_presets = TRUE, export_masks = FALSE,
           output_to_dir = FALSE;
  gboolean print_paths = FALSE, print_paths_as_flags = FALSE;

  GList* inputs = NULL;

  dt_colorspaces_color_profile_type_t icc_type = DT_COLORSPACE_NONE;
  gchar *icc_filename = NULL;
  dt_iop_color_intent_t icc_intent = DT_INTENT_LAST;
  int pq_peak_nits = 0;

  int k;
  for(k = 1; k < argc; k++)
  {
    if(arg[k][0] == '-')
    {
      if(!strcmp(arg[k], "--help") || !strcmp(arg[k], "-h"))
      {
        usage(arg[0]);
        if(k+1 < argc) {
          if(!strcmp(arg[k+1], "icc-type"))
            icc_types();
          if(!strcmp(arg[k+1], "icc-intent"))
            icc_intents();
        }
        exit(1);
      }
      else if(!strcmp(arg[k], "--version") || !strcmp(arg[k], "-v"))
      {
          printf("darktable %s\nCopyright (C) 2012-%s Johannes Hanika and other contributors.\n\n",darktable_package_version, darktable_last_commit_year);
          printf("See %s for detailed documentation.\n", PACKAGE_DOCS);
          printf("See %s to report bugs.\n",PACKAGE_BUGREPORT);
          exit(0);
      }
      else if(!strcmp(arg[k], "--width") && argc > k + 1)
      {
        k++;
        width = MAX(atoi(arg[k]), 0);
      }
      else if(!strcmp(arg[k], "--height") && argc > k + 1)
      {
        k++;
        height = MAX(atoi(arg[k]), 0);
      }
      else if(!strcmp(arg[k], "--bpp") && argc > k + 1)
      {
        k++;
        bpp = MAX(atoi(arg[k]), 0);
        fprintf(stderr, "%s %d\n",
                _("TODO: sorry, due to API restrictions we currently cannot set the BPP to"), bpp);
      }
      else if(!strcmp(arg[k], "--hq") && argc > k + 1)
      {
        k++;
        gchar *str = g_ascii_strup(arg[k], -1);
        if(!g_strcmp0(str, "0") || !g_strcmp0(str, "FALSE"))
          high_quality = FALSE;
        else if(!g_strcmp0(str, "1") || !g_strcmp0(str, "TRUE"))
          high_quality = TRUE;
        else
        {
          fprintf(stderr, "%s: %s\n", _("unknown option for --hq"), arg[k]);
          usage(arg[0]);
          exit(1);
        }
        g_free(str);
      }
      else if(!strcmp(arg[k], "--export_masks") && argc > k + 1)
      {
        k++;
        gchar *str = g_ascii_strup(arg[k], -1);
        if(!g_strcmp0(str, "0") || !g_strcmp0(str, "FALSE"))
          export_masks = FALSE;
        else if(!g_strcmp0(str, "1") || !g_strcmp0(str, "TRUE"))
          export_masks = TRUE;
        else
        {
          fprintf(stderr, "%s: %s\n", _("unknown option for --export_masks"), arg[k]);
          usage(arg[0]);
          exit(1);
        }
        g_free(str);
      }
      else if(!strcmp(arg[k], "--upscale") && argc > k + 1)
      {
        k++;
        gchar *str = g_ascii_strup(arg[k], -1);
        if(!g_strcmp0(str, "0") || !g_strcmp0(str, "FALSE"))
          upscale = FALSE;
        else if(!g_strcmp0(str, "1") || !g_strcmp0(str, "TRUE"))
          upscale= TRUE;
        else
        {
          fprintf(stderr, "%s: %s\n", _("unknown option for --upscale"), arg[k]);
          usage(arg[0]);
          exit(1);
        }
        g_free(str);
      }
      else if(!strcmp(arg[k], "--style") && argc > k + 1)
      {
        k++;
        style = arg[k];
      }
      else if(!strcmp(arg[k], "--style-overwrite"))
      {
        style_overwrite = TRUE;
      }
      else if(!strcmp(arg[k], "--apply-custom-presets") && argc > k + 1)
      {
        k++;
        gchar *str = g_ascii_strup(arg[k], -1);
        if(!g_strcmp0(str, "0") || !g_strcmp0(str, "FALSE"))
          custom_presets = FALSE;
        else if(!g_strcmp0(str, "1") || !g_strcmp0(str, "TRUE"))
          custom_presets = TRUE;
        else
        {
          fprintf(stderr, "%s: %s\n", _("unknown option for --apply-custom-presets"), arg[k]);
          usage(arg[0]);
          exit(1);
        }
        g_free(str);
      }
      else if(!strcmp(arg[k], "--out-ext") && argc > k + 1)
      {
        k++;
        if(strlen(arg[k])> DT_MAX_OUTPUT_EXT_LENGTH)
        {
          fprintf(stderr, "%s: %s\n", _("too long ext for --out-ext"), arg[k]);
          usage(arg[0]);
          exit(1);
        }
        if(*arg[k] == '.')
        {
          //remove dot ;)
          arg[k]++;
        }
        output_ext = g_strdup(arg[k]);
      }
      else if(!strcmp(arg[k], "--import") && argc > k + 1)
      {
        k++;
        if(g_file_test(arg[k], G_FILE_TEST_EXISTS))
          inputs = g_list_prepend(inputs, g_strdup(arg[k]));
        else
          fprintf(stderr, _("notice: input file or dir '%s' doesn't exist, skipping\n"), arg[k]);
      }
      else if(!strcmp(arg[k], "--library") && argc > k + 1)
      {
        k++;
        library = arg[k];
        if(!strcmp(library, ":memory:"))
        {
          fprintf(stderr, _("empty in-memory library is useless for darktable cli export\n"));
          usage(arg[0]);
          exit(1);
        }

      }
      else if(!strcmp(arg[k], "--icc-type") && argc > k + 1)
      {
        k++;
        gchar *str = g_ascii_strup(arg[k], -1);
        icc_type = get_icc_type(str);
        g_free(str);
        if(icc_type >= DT_COLORSPACE_LAST){
          fprintf(stderr, _("incorrect ICC type for --icc-type: '%s'\n"), arg[k]);
          icc_types();
          usage(arg[0]);
          exit(1);
        }
      }
      else if(!strcmp(arg[k], "--icc-file") && argc > k + 1)
      {
        k++;
        if(g_file_test(arg[k], G_FILE_TEST_EXISTS) && ! g_file_test(arg[k], G_FILE_TEST_IS_DIR))
        {
          if(icc_filename)
            g_free(icc_filename);
          icc_filename = g_strdup(arg[k]);
        }
        else
          fprintf(stderr, _("notice: ICC file '%s' doesn't exist, skipping\n"), arg[k]);
      }
      else if(!strcmp(arg[k], "--icc-intent") && argc > k + 1)
      {
        k++;
        gchar *str = g_ascii_strup(arg[k], -1);
        icc_intent = get_icc_intent(str);
        g_free(str);
        if(icc_intent >= DT_INTENT_LAST){
          fprintf(stderr, _("incorrect ICC intent for --icc-intent: '%s'\n"), arg[k]);
          icc_intents();
          usage(arg[0]);
          exit(1);
        }
      }
      else if(!strcmp(arg[k], "--pq-peak") && argc > k + 1)
      {
        k++;
        pq_peak_nits = atoi(arg[k]);
        if(pq_peak_nits < DT_HDR_REFERENCE_WHITE_NITS || pq_peak_nits > 10000)
        {
          fprintf(stderr, _("incorrect PQ peak for --pq-peak: '%s'\n"), arg[k]);
          usage(arg[0]);
          exit(1);
        }
      }
      else if(!strcmp(arg[k], "-v") || !strcmp(arg[k], "--verbose"))
      {
        verbose = TRUE;
      }
      else if(!strcmp(arg[k], "--core"))
      {
        // everything from here on should be passed to the core
        k++;
        break;
      }
      else if(!strcmp(arg[k], "--print-paths"))
      {
        print_paths = TRUE;
        print_paths_as_flags = FALSE;
      }
      else if(!strcmp(arg[k], "--print-paths-as-flags"))
      {
        print_paths_as_flags = TRUE;
        print_paths = FALSE;
      }
      else
      {
        fprintf(stderr, _("warning: unknown option '%s'\n"), arg[k]);
      }
    }
    else
    {
      if(file_counter == 0)
        input_filename = arg[k];
      else if(file_counter == 1)
        xmp_filename = arg[k];
      else if(file_counter == 2)
      {
        output_filename = g_strdup(arg[k]);
      }
      file_counter++;
    }
  }

  int m_argc = 0;
  char **m_arg = malloc(sizeof(char *) * (6 + argc - k + 1));
  m_arg[m_argc++] = "darktable-cli";
  m_arg[m_argc++] = "--library";
  m_arg[m_argc++] = library ? library : ":memory:";
  m_arg[m_argc++] = "--conf";
  m_arg[m_argc++] = "write_sidecar_files=never";
  for(; k < argc; k++) m_arg[m_argc++] = arg[k];
  if(print_paths_as_flags)
    m_arg[m_argc++] = "--print-paths-as-flags";
  else if(print_paths)
    m_arg[m_argc++] = "--print-paths";
  m_arg[m_argc] = NULL;

  if(print_paths || print_paths_as_flags)
  {
    // dt_init() resolves and prints the paths, then exit()s directly -
    // skip the input/output file requirements below, they don't apply
    // to a paths query.
    dt_init(m_argc, m_arg, FALSE, custom_presets, NULL);
  }

  gboolean args_error = FALSE;
  if(inputs && file_counter < 1)
  {
    fprintf(stderr, _("error: output file or directory must be specified\n\n"));
    args_error = TRUE;
  }
  else if(!inputs && file_counter < 2)
  {
    if(file_counter == 0)
      fprintf(stderr, _("error: input file and output file must be specified\n\n"));
    else
      fprintf(stderr, _("error: output file or directory must be specified\n\n"));
    args_error = TRUE;
  }
  else if(file_counter > 3)
  {
    fprintf(stderr, _("error: too many positional arguments\n\n"));
    args_error = TRUE;
  }
  else if(inputs && file_counter == 3)
  {
    fprintf(stderr, _("error: input file and import opts specified! that's not supported!\n"));
    args_error = TRUE;
  }

  if(args_error)
  {
    usage(arg[0]);
    free(m_arg);
    g_free(output_filename);
    g_free(output_ext);
    g_list_free_full(inputs, g_free);
    exit(1);
  }

  if(inputs && file_counter == 1)
  {
    //user specified inputs as options, and only dest is present
    if(output_filename)
      g_free(output_filename);
    output_filename = g_strdup(input_filename);
    input_filename = xmp_filename = NULL;
  }
  else if(inputs && file_counter == 2)
  {
    // inputs as options, xmp & output specified
    if(output_filename)
      g_free(output_filename);
    output_filename = g_strdup(xmp_filename);
    xmp_filename = input_filename;
    input_filename = NULL;
  }
  else if(file_counter == 2)
  {
    // assume no xmp file given
    if(output_filename)
      g_free(output_filename);
    output_filename = g_strdup(xmp_filename);
    xmp_filename = NULL;
  }

  if(!inputs && input_filename)
  {
    // input is present as param
    inputs = g_list_prepend(inputs, g_strdup(input_filename));
    input_filename = NULL;
  }

  // auto-detect XMP sidecar: darktable's import reads <input>.xmp automatically,
  // so only check for existence to decide whether to suppress the "no XMP" notice.
  if(!xmp_filename && !library && ! _inputs_have_xmp_sidecar(inputs))
    fprintf(stderr, "%s\n", _("notice: no XMP sidecar file nor library path provided, using default settings for export"));

  if(g_file_test(output_filename, G_FILE_TEST_IS_DIR))
  {
    output_to_dir = TRUE;
    if(!output_ext)
    {
      output_ext = g_strdup("jpg");
    }
    fprintf(stderr, _("notice: output location is a directory. assuming '%s/$(FILE_NAME).%s' output pattern"), output_filename, output_ext);
    fprintf(stderr, "\n");
    gchar* temp_of = g_strdup(output_filename);
    g_free(output_filename);
    if(g_str_has_suffix(temp_of, "/"))
      temp_of[strlen(temp_of) - 1] = '\0';
    output_filename = g_strconcat(temp_of, "/$(FILE_NAME)", NULL);
    g_free(temp_of);
  }

  // the output file already exists, so there will be a sequence number added
  if(g_file_test(output_filename, G_FILE_TEST_EXISTS) && !output_to_dir)
  {
    if(!output_ext || (output_ext && g_str_has_suffix(output_filename, output_ext) && !g_strcmp0(output_ext,strrchr(output_filename, '.')+1))){
      //output file exists or there's output ext specified and it's same as file...
      fprintf(stderr, "%s\n", _("output file already exists, it will get renamed"));
    }
    //TODO: test if file with replaced ext exists
    // or not if we decide we don't replace file ext with output ext specified
  }

  // init dt without gui and without data.db:
  if(dt_init(m_argc, m_arg, FALSE, custom_presets, NULL))
  {
    free(m_arg);
    g_free(output_filename);
    if(output_ext)
      g_free(output_ext);
    if(inputs)
      g_list_free_full(inputs, g_free);
    exit(1);
  }

  // When --library was provided, use the DB history; otherwise keep XMP override mode.
  darktable.prefer_library_history = (library != NULL);

  GList *id_list = NULL;

  for(GList *l = inputs; l != NULL; l=g_list_next(l))
  {
    gchar* input = l->data;

    if(g_file_test(input, G_FILE_TEST_IS_DIR))
    {
      //const dt_filmid_t filmid = dt_film_import(input);
      dt_film_t film;
      dt_filmid_t filmid = dt_film_new(&film, input);
      //if(!filmid)
      if(!dt_is_valid_filmid(filmid))
      {
        fprintf(stderr, _("error: can't open folder %s"), input);
        fprintf(stderr, "\n");
        continue;
      }
      // Based on dt_pathlist_import_create in control/jobs/film_jobs.c
      GDir *cdir = g_dir_open(input, 0, NULL);
      if(cdir)
      {
        const gchar *fname;
        while((fname = g_dir_read_name(cdir)) != NULL)
        {
          if(fname[0] == '.') continue;  // skip hidden files
          gchar *fullname = g_build_filename(input, fname, NULL);
          if(!g_file_test(fullname, G_FILE_TEST_IS_DIR) && dt_supported_image(fname))
          {
            // Import each supported image file directly
            const dt_imgid_t imgid = dt_image_import(filmid, fullname, TRUE, FALSE);
            if(dt_is_valid_imgid(imgid))
            {
              id_list = g_list_append(id_list, GINT_TO_POINTER(imgid));
            }
            else
            {
              fprintf(stderr, _("error: can't import file %s"), fullname);
              fprintf(stderr, "\n");
            }
          }
          g_free(fullname);
        }
        g_dir_close(cdir);
      }
      else
      {
        fprintf(stderr, _("error: can't read directory %s"), input);
        fprintf(stderr, "\n");
        continue;
      }
    }
    else
    {
      dt_film_t film;
      dt_filmid_t filmid = NO_FILMID;

      gchar *directory = g_path_get_dirname(input);
      filmid = dt_film_new(&film, directory);
      const dt_imgid_t id = dt_image_import(filmid, input, TRUE, FALSE);
      g_free(directory);
      if(!dt_is_valid_imgid(id))
      {
        fprintf(stderr, _("error: can't open file %s"), input);
        fprintf(stderr, "\n");
        continue;
      }
      id_list = g_list_append(id_list, GINT_TO_POINTER(id));
    }
  }

  //we no longer need inputs
  if(inputs)
      g_list_free_full(inputs, g_free);
  inputs = NULL;

  const int total = g_list_length(id_list);

  if(total == 0)
  {
    fprintf(stderr, _("no images to export, aborting\n"));
    free(m_arg);
    g_free(output_filename);
    if(output_ext)
      g_free(output_ext);
    exit(1);
  }

  // attach xmp, if requested:
  if(xmp_filename)
  {
    for(GList *iter = id_list; iter; iter = g_list_next(iter))
    {
      int id = GPOINTER_TO_INT(iter->data);
      dt_image_t *image = dt_image_cache_get(id, 'w');
      if(dt_exif_xmp_read(image, xmp_filename, FALSE))
      {
        fprintf(stderr, _("error: can't open XMP file %s"), xmp_filename);
        fprintf(stderr, "\n");
        free(m_arg);
        g_free(output_filename);
        if(output_ext)
          g_free(output_ext);
        exit(1);
      }
      // don't write new xmp:
      dt_image_cache_write_release(image, DT_IMAGE_CACHE_RELAXED);
    }
  }

  // print the history stack. only look at the first image and assume all got the same processing applied
  if(verbose)
  {
    int id = GPOINTER_TO_INT(id_list->data);
    gchar *history = dt_history_get_items_as_string(id, 0);
    if(history)
      printf("%s\n", history);
    else
      printf("[%s]\n", _("empty history stack"));
  }

  if(!output_ext)
  {
    // by this point we're sure output is not dir, there's no output ext specified
    // so only place to look for it is in filename
    // try to find out the export format from the output_filename
    char *ext = strrchr(output_filename, '.');
    if(ext && strlen(ext) > DT_MAX_OUTPUT_EXT_LENGTH)
    {
      // too long ext, no point in wasting time
      fprintf(stderr, _("too long output file extension: %s\n"), ext);
      usage(arg[0]);
      g_free(output_filename);
      exit(1);
    }
    else if(!ext || strlen(ext) <= 1)
    {
      // no ext or empty ext, no point in wasting time
      fprintf(stderr, _("no output file extension given\n"));
      usage(arg[0]);
      g_free(output_filename);
      exit(1);
    }
    *ext = '\0';
    ext++;
    output_ext = g_strdup(ext);
  } else {
    // check and remove redundant file ext
    char *ext = strrchr(output_filename, '.');
    if(ext && (!strcmp(output_ext, ext+1)
               || (!strcmp(output_ext, "uhdr")
                   && (!g_ascii_strcasecmp(ext, ".jpg") || !g_ascii_strcasecmp(ext, ".jpeg")))))
    {
      *ext = '\0';
    }
  }

  if(!strcmp(output_ext, "jpg"))
  {
    g_free(output_ext);
    output_ext = g_strdup("jpeg");
  }

  if(!strcmp(output_ext, "uhdr"))
  {
    g_free(output_ext);
    output_ext = g_strdup("ultrahdr");
  }

  if(!strcmp(output_ext, "tif"))
  {
    g_free(output_ext);
    output_ext = g_strdup("tiff");
  }

  if(!strcmp(output_ext, "jxl"))
  {
    g_free(output_ext);
    output_ext = g_strdup("jpegxl");
  }

  // init the export data structures
  dt_imageio_module_format_t *format;
  dt_imageio_module_storage_t *storage;
  dt_imageio_module_data_t *sdata, *fdata;

  storage = dt_imageio_get_storage_by_name("disk"); // only exporting to disk makes sense
  if(storage == NULL)
  {
    fprintf(
        stderr, "%s\n",
        _("cannot find disk storage module. please check your installation, something seems to be broken."));
    free(m_arg);
    g_free(output_filename);
    g_free(output_ext);
    exit(1);
  }

  sdata = storage->get_params(storage);
  if(sdata == NULL)
  {
    fprintf(stderr, "%s\n", _("failed to get parameters from storage module, aborting export ..."));
    free(m_arg);
    g_free(output_filename);
    g_free(output_ext);
    exit(1);
  }

  // and now for the really ugly hacks. don't tell your children about this one or they won't sleep at night
  // any longer ...
  g_strlcpy((char *)sdata, output_filename, DT_MAX_PATH_FOR_PARAMS);
  // all is good now, the last line didn't happen.
  g_free(output_filename);

  format = dt_imageio_get_format_by_name(output_ext);
  if(format == NULL)
  {
    fprintf(stderr, _("unknown extension '.%s'"), output_ext);
    fprintf(stderr, "\n");
    free(m_arg);
    g_free(output_ext);
    exit(1);
  }

  fdata = format->get_params(format);
  if(fdata == NULL)
  {
    fprintf(stderr, "%s\n", _("failed to get parameters from format module, aborting export ..."));
    free(m_arg);
    g_free(output_ext);
    exit(1);
  }
  g_free(output_ext);

  uint32_t w, h, fw, fh, sw, sh;
  fw = fh = sw = sh = 0;
  storage->dimension(storage, sdata, &sw, &sh);
  format->dimension(format, fdata, &fw, &fh);

  if(sw == 0 || fw == 0)
    w = sw > fw ? sw : fw;
  else
    w = sw < fw ? sw : fw;

  if(sh == 0 || fh == 0)
    h = sh > fh ? sh : fh;
  else
    h = sh < fh ? sh : fh;

  fdata->max_width = width;
  fdata->max_height = height;
  fdata->max_width = (w != 0 && fdata->max_width > w) ? w : fdata->max_width;
  fdata->max_height = (h != 0 && fdata->max_height > h) ? h : fdata->max_height;
  fdata->style[0] = '\0';
  fdata->style_append = 1; // make append the default and override with --style-overwrite

  if(style)
  {
    g_strlcpy((char *)fdata->style, style, DT_MAX_STYLE_NAME_LENGTH);
    fdata->style[127] = '\0';
    if(style_overwrite)
      fdata->style_append = 0;
  }

  if(storage->initialize_store)
  {
    storage->initialize_store(storage, sdata, &format, &fdata, &id_list, high_quality, upscale);

    format->set_params(format, fdata, format->params_size(format));
    storage->set_params(storage, sdata, storage->params_size(storage));
  }

  // TODO: add a callback to set the bpp without going through the config

  // the peak belongs to a PQ profile, which the override must name
  if(pq_peak_nits && dt_colorspaces_hdr_transfer(icc_type) != DT_HDR_PQ)
    fprintf(stderr, _("notice: --pq-peak applies to a PQ --icc-type only, ignoring\n"));
  dt_color_target_t icc = { .type = icc_type, .intent = icc_intent,
                             .bpc = dt_conf_get_bool("plugins/lighttable/export/black_point_compensation") };
  g_strlcpy(icc.filename, icc_filename ? icc_filename : "", sizeof(icc.filename));
  icc.headroom = (pq_peak_nits
                  ? pq_peak_nits
                  : dt_confgen_get_int("plugins/lighttable/export/pq_peak_nits", DT_DEFAULT))
                 / DT_HDR_REFERENCE_WHITE_NITS;

  int num = 1, res = 0;
  for(GList *iter = id_list; iter; iter = g_list_next(iter), num++)
  {
    const int id = GPOINTER_TO_INT(iter->data);
    dt_export_metadata_t metadata;
    // TODO: have a parameter in command line to get the export presets
    if(custom_presets)
    {
      metadata.flags = dt_lib_export_metadata_get_conf_flags();
      metadata.list = dt_util_str_to_glist("\1", dt_lib_export_metadata_get_conf());
      if(metadata.list)
        metadata.list = g_list_remove(metadata.list, metadata.list->data);
    }
    else
    {
      metadata.flags = dt_lib_export_metadata_default_flags();
      metadata.list = NULL;
    }
    if(storage->store(storage, sdata, id, format, fdata, num, total, high_quality,
                      upscale, FALSE, 1.0, export_masks,
                      &icc, &metadata) != 0)
      res = 1;

    // a batch never comes back to an image, so its decoded raw would only
    // keep memory from the next ones until the full cache fills up
    dt_mipmap_cache_evict_at_size(id, DT_MIPMAP_FULL);
  }

  // cleanup time
  if(storage->finalize_store) storage->finalize_store(storage, sdata);
  storage->free_params(storage, sdata);
  format->free_params(format, fdata);
  g_list_free(id_list);

  if(icc_filename)
    g_free(icc_filename);

  dt_cleanup();

  free(m_arg);
  exit(res);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
