/*
 * km225-pappl - minimal PAPPL printer application for the Konica Minolta
 * bizhub 205i/225i/245i GDI printer, using the vendor 245igdirf CUPS filter
 * from the official BH225iGDILinux driver package.
 *
 * Built only against system PAPPL/libcups; no other project is reused.
 *
 * The filter reads a CUPS raster page and writes the device (PJL + JBIG1)
 * stream.  This app buffers each raster page, rotates even pages 180 degrees
 * for duplex (the 206/225i binds the back itself), then runs the vendor filter
 * and sends its output to the PAPPL device.
 */

#include <pappl/pappl.h>
#include <cups/cups.h>
#include <cups/raster.h>
#include <libusb-1.0/libusb.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define VERSION "1.0"

#define KM_LOG(fmt, ...) do { \
  fprintf(stderr, "km225: " fmt "\n", ##__VA_ARGS__); \
  fflush(stderr); \
} while (0)

static const char *g_filter = NULL;	/* path to 245igdirf */
static const char *g_ppd    = NULL;	/* prepared PPD for the filter */
static const char *g_driver = NULL;	/* driver data directory */
static libusb_device_handle *g_usb = NULL; /* claimed bizhub 206 interface 1 */

/* Open the 206's vendor GDI interface (USB 132b:232b, interface 1, EP 0x01). */
static bool
km_usb_open(void)
{
  libusb_device **list = NULL;
  ssize_t count;

  if (libusb_init(NULL) < 0)
    return (false);
  count = libusb_get_device_list(NULL, &list);
  for (ssize_t i = 0; i < count; i ++)
  {
    struct libusb_device_descriptor desc;

    if (libusb_get_device_descriptor(list[i], &desc) < 0)
      continue;
    if (desc.idVendor != 0x132b || desc.idProduct != 0x232b)
      continue;
    if (libusb_open(list[i], &g_usb) < 0)
      continue;
    if (libusb_kernel_driver_active(g_usb, 1) == 1)
      libusb_detach_kernel_driver(g_usb, 1);
    if (libusb_claim_interface(g_usb, 1) == 0)
    {
      KM_LOG("USB interface 1 claimed");
      libusb_free_device_list(list, 1);
      return (true);
    }
    libusb_close(g_usb);
    g_usb = NULL;
  }
  if (list)
    libusb_free_device_list(list, 1);
  KM_LOG("unable to claim USB interface 1");
  return (false);
}

static void
km_usb_close(void)
{
  if (g_usb)
  {
    libusb_release_interface(g_usb, 1);
    libusb_close(g_usb);
    g_usb = NULL;
  }
}

/* Write device data: direct USB when claimed, otherwise the PAPPL device. */
static bool
km_write_out(pappl_device_t *device, const unsigned char *data, size_t len)
{
  if (g_usb)
  {
    size_t off = 0;
    while (off < len)
    {
      int n = 0;
      int chunk = (int)(len - off > 8192 ? 8192 : len - off);
      int rc = libusb_bulk_transfer(g_usb, 0x01, (unsigned char *)data + off,
                                    chunk, &n, 5000);
      if (rc < 0 || n <= 0)
        return (false);
      off += (size_t)n;
    }
    return (true);
  }
  return (papplDeviceWrite(device, data, len) == (ssize_t)len);
}

typedef struct
{
  cups_page_header2_t	header;
  unsigned char		*pixels;
  size_t		size;
} km_page_t;

typedef struct
{
  km_page_t	*pages;
  unsigned	count;
  unsigned	allocated;
  unsigned	page;
  char		options[2048];
  bool		duplex;
  bool		short_edge;
} km_job_t;

static pappl_pr_driver_t drivers[] =
{
  {
    "km225-245igdi",
    "Konica Minolta bizhub 205i/225i/245i (vendor 245igdi)",
    "MFG:KONICA MINOLTA;MDL:bizhub 225i;",
    NULL
  }
};

/* Return our driver name for a matching device, else NULL. */
static bool	km_filter_raster_file(const char *rasname, const char *opts, pappl_device_t *device);
static bool	km_printfile(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device);
static bool	km_start_job(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device);
static bool	km_start_page(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page);
static bool	km_write_line(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned y, const unsigned char *line);
static bool	km_end_page(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page);
static bool	km_end_job(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device);

static const char *
autoadd_cb(const char *device_info, const char *device_uri, const char *device_id, void *data)
{
  (void)device_uri;
  (void)data;

  if (!device_id)
    return (NULL);

  if (strstr(device_id, "205i") || strstr(device_id, "225i") ||
      strstr(device_id, "245i") || strstr(device_id, "206"))
    return (drivers[0].name);

  if (device_info && (strstr(device_info, "KONICA") || strstr(device_info, "Konica")))
    return (drivers[0].name);

  return (NULL);
}

static bool
driver_cb(pappl_system_t *system, const char *driver_name, const char *device_uri,
          const char *device_id, pappl_pr_driver_data_t *driver_data,
          ipp_t **driver_attrs, void *data)
{
  (void)system;
  (void)device_uri;
  (void)device_id;
  (void)driver_attrs;
  (void)data;

  if (strcmp(driver_name, drivers[0].name))
    return (false);

  if (!g_filter || !g_ppd || !g_driver)
  {
    fprintf(stderr, "km225-pappl: set KM225_FILTER, KM225_PPD and KM225_DRIVER_DIR\n");
    return (false);
  }

  if (access(g_filter, X_OK) || access(g_ppd, R_OK))
  {
    fprintf(stderr, "km225-pappl: filter or PPD not accessible: %s / %s\n", g_filter, g_ppd);
    return (false);
  }

  strlcpy(driver_data->make_and_model, "Konica Minolta bizhub 225i (vendor 245igdi)",
          sizeof(driver_data->make_and_model));
  /* PAPPL has no built-in PDF->raster filter. Declare PDF as our raw format
   * and do the conversion + GDI encoding in km_printfile(). */
  driver_data->format       = "application/pdf";
  driver_data->printfile_cb = km_printfile;
  driver_data->ppm   = 22;
  driver_data->kind  = PAPPL_KIND_DOCUMENT;

  driver_data->raster_types     = PAPPL_PWG_RASTER_TYPE_BLACK_8;
  driver_data->force_raster_type = PAPPL_PWG_RASTER_TYPE_BLACK_8;
  driver_data->color_supported  = PAPPL_COLOR_MODE_MONOCHROME;
  driver_data->color_default    = PAPPL_COLOR_MODE_MONOCHROME;
  driver_data->content_default  = PAPPL_CONTENT_AUTO;
  driver_data->quality_default  = IPP_QUALITY_NORMAL;
  driver_data->sides_supported  = PAPPL_SIDES_ONE_SIDED |
                                  PAPPL_SIDES_TWO_SIDED_LONG_EDGE |
                                  PAPPL_SIDES_TWO_SIDED_SHORT_EDGE;
  driver_data->sides_default    = PAPPL_SIDES_ONE_SIDED;
  /* We rotate even raster pages ourselves, so tell PAPPL not to. */
  driver_data->duplex = PAPPL_DUPLEX_NONE;

  driver_data->num_resolution  = 1;
  driver_data->x_resolution[0] = 600;
  driver_data->y_resolution[0] = 600;
  driver_data->x_default       = 600;
  driver_data->y_default       = 600;

  driver_data->num_media       = 1;
  driver_data->media[0]        = "iso_a4_210x297mm";
  strlcpy(driver_data->media_default.size_name, "iso_a4_210x297mm",
          sizeof(driver_data->media_default.size_name));
  driver_data->media_default.size_width  = 21000;
  driver_data->media_default.size_length = 29700;

  KM_LOG("driver_cb %s: format=%s printfile=%p", driver_name,
         driver_data->format, (void *)(uintptr_t)driver_data->printfile_cb);
  driver_data->rstartjob_cb  = km_start_job;
  driver_data->rstartpage_cb = km_start_page;
  driver_data->rwriteline_cb = km_write_line;
  driver_data->rendpage_cb   = km_end_page;
  driver_data->rendjob_cb    = km_end_job;
  return (true);
}

/* --- raster callbacks ---------------------------------------------------- */

static bool
km_start_job(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device)
{
  km_job_t *j = (km_job_t *)calloc(1, sizeof(km_job_t));
  const char *sides = "one-sided";
  const char *duplex_opt = "Duplex=None";

  (void)device;
  if (!j)
    return (false);

  j->duplex = options->sides != PAPPL_SIDES_ONE_SIDED;
  j->short_edge = options->sides == PAPPL_SIDES_TWO_SIDED_SHORT_EDGE;
  if (options->sides == PAPPL_SIDES_TWO_SIDED_LONG_EDGE)
  {
    sides = "two-sided-long-edge";
    duplex_opt = "Duplex=DuplexNoTumble";
  }
  else if (options->sides == PAPPL_SIDES_TWO_SIDED_SHORT_EDGE)
  {
    sides = "two-sided-short-edge";
    /* Vendor binding names are inverted: Tumble selects LONGEDGE. */
    duplex_opt = "Duplex=DuplexTumble";
  }

  snprintf(j->options, sizeof(j->options),
           "PageSize=%s media=%s %s sides=%s ColorModel=Gray "
           "Resolution=%dx%dDPI Duplexer=true back-side-orientation=Normal",
           options->media.size_name[0] ? options->media.size_name : "iso_a4_210x297mm",
           options->media.size_name[0] ? options->media.size_name : "iso_a4_210x297mm",
           duplex_opt,
           sides,
           options->printer_resolution[0] ? options->printer_resolution[0] : 600,
           options->printer_resolution[1] ? options->printer_resolution[1] : 600);

  papplJobSetData(job, j);
  KM_LOG("start job %d: %s", papplJobGetID(job), j->options);
  if (!km_usb_open())
    return (false);
  return (true);
}

static bool
km_start_page(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page)
{
  km_job_t *j = (km_job_t *)papplJobGetData(job);
  size_t size;

  (void)device;
  (void)page;
  if (!j)
    return (false);

  size = (size_t)options->header.cupsBytesPerLine * options->header.cupsHeight;
  if (!size || size > (size_t)256 * 1024 * 1024)
    return (false);

  if (j->count == j->allocated)
  {
    unsigned next = j->allocated ? j->allocated * 2 : 4;
    km_page_t *p = (km_page_t *)realloc(j->pages, next * sizeof(km_page_t));
    if (!p)
      return (false);
    memset(p + j->allocated, 0, (next - j->allocated) * sizeof(km_page_t));
    j->pages = p;
    j->allocated = next;
  }

  KM_LOG("start page %u: %ux%u bpp=%u bpc=%u bytes/line=%u size=%zu",
         page, options->header.cupsWidth, options->header.cupsHeight,
         options->header.cupsBitsPerPixel, options->header.cupsBitsPerColor,
         options->header.cupsBytesPerLine, size);

  km_page_t *pg = j->pages + j->count;
  pg->pixels = (unsigned char *)malloc(size);
  if (!pg->pixels)
    return (false);
  memset(pg->pixels, 0, size);
  pg->size = size;
  pg->header = options->header;
  j->count ++;
  j->page ++;
  return (true);
}

static bool
km_write_line(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device,
              unsigned y, const unsigned char *line)
{
  km_job_t *j = (km_job_t *)papplJobGetData(job);
  km_page_t *pg;

  (void)options;
  (void)device;
  if (!j || !j->count)
    return (false);

  pg = j->pages + j->count - 1;
  if (y >= pg->header.cupsHeight)
    return (true);
  memcpy(pg->pixels + (size_t)y * pg->header.cupsBytesPerLine,
         line, pg->header.cupsBytesPerLine);
  return (true);
}

/* Rotate a page 180 degrees in place (8-bit grayscale only). */
static void
km_rotate180(unsigned char *p, size_t width, size_t height)
{
  size_t y;

  for (y = 0; y < height / 2; y ++)
  {
    unsigned char *top = p + y * width;
    unsigned char *bottom = p + (height - 1 - y) * width;
    size_t x;

    for (x = 0; x < width; x ++)
    {
      unsigned char tmp = top[x];
      top[x] = bottom[width - 1 - x];
      bottom[width - 1 - x] = tmp;
    }
  }

  if (height & 1)
  {
    unsigned char *mid = p + (height / 2) * width;
    size_t x;

    for (x = 0; x < width / 2; x ++)
    {
      unsigned char tmp = mid[x];
      mid[x] = mid[width - 1 - x];
      mid[width - 1 - x] = tmp;
    }
  }
}

/* Write one page to a CUPS raster file, run the vendor filter, send output. */
static bool
km_render_page(km_job_t *j, pappl_device_t *device, km_page_t *pg, unsigned page_no)
{
  char rasname[] = "/var/tmp/km225ras-XXXXXX";
  char prnname[] = "/var/tmp/km225prn-XXXXXX";
  int rasfd = -1, prnfd = -1;
  cups_raster_t *ras = NULL;
  pid_t pid;
  int status = 0;
  bool ok = false;

  if (j->duplex && page_no % 2 == 0 &&
      pg->header.cupsBitsPerPixel == 8 && pg->header.cupsBitsPerColor == 8)
    km_rotate180(pg->pixels, pg->header.cupsBytesPerLine, pg->header.cupsHeight);

  rasfd = mkstemp(rasname);
  prnfd = mkstemp(prnname);
  if (rasfd < 0 || prnfd < 0)
    goto done;

  ras = cupsRasterOpen(rasfd, CUPS_RASTER_WRITE);
  if (!ras)
    goto done;
  if (!cupsRasterWriteHeader2(ras, &pg->header))
    goto done;
  if (cupsRasterWritePixels(ras, pg->pixels, (unsigned)pg->size) != (unsigned)pg->size)
    goto done;
  cupsRasterClose(ras);
  ras = NULL;
  lseek(rasfd, 0, SEEK_SET);

  pid = fork();
  if (pid < 0)
    goto done;
  if (pid == 0)
  {
    setenv("PPD", g_ppd, 1);
    dup2(rasfd, STDIN_FILENO);
    dup2(prnfd, STDOUT_FILENO);
    execl(g_filter, "245igdirf", "1", "km225", "km225-pappl", "1",
          j->options, rasname, (char *)NULL);
    _exit(127);
  }
  if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
  {
    KM_LOG("245igdirf failed: status=%d (file=%s)",
           WIFEXITED(status) ? WEXITSTATUS(status) : -1, rasname);
    goto done;
  }
  KM_LOG("page %u: filter OK, %zu bytes raster", page_no, pg->size);

  {
    unsigned char buffer[65536];
    ssize_t n;
    size_t total = 0;
    lseek(prnfd, 0, SEEK_SET);
    while ((n = read(prnfd, buffer, sizeof(buffer))) > 0)
    {
      if (!km_write_out(device, buffer, (size_t)n))
        goto done;
      total += (size_t)n;
    }
    if (n < 0)
      goto done;
    KM_LOG("page %u: wrote %zu bytes to device", page_no, total);
  }
  usleep(400000);	/* let the printer finish this sheet */
  ok = true;

done:
  if (ras)
    cupsRasterClose(ras);
  if (rasfd >= 0)
    close(rasfd);
  if (prnfd >= 0)
    close(prnfd);
  unlink(rasname);
  unlink(prnname);
  return (ok);
}

static bool
km_end_page(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page)
{
  km_job_t *j = (km_job_t *)papplJobGetData(job);

  (void)options;
  (void)page;
  if (!j || !j->count)
    return (true);

  /* Rendering is deferred to km_end_job so all pages go to one filter job. */
  (void)device;
  return (true);
}

static bool
km_end_job(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device)
{
  km_job_t *j = (km_job_t *)papplJobGetData(job);
  char rasname[] = "/var/tmp/km225ras-XXXXXX";
  int rasfd = -1;
  cups_raster_t *ras = NULL;
  bool ok = false;
  unsigned i;

  (void)options;
  if (!j)
    return (true);

  rasfd = mkstemp(rasname);
  if (rasfd >= 0 && (ras = cupsRasterOpen(rasfd, CUPS_RASTER_WRITE)) != NULL)
  {
    for (i = 0; i < j->count; i ++)
    {
      km_page_t *pg = j->pages + i;
      if (j->duplex && !j->short_edge && i % 2 == 1 &&
          pg->header.cupsBitsPerPixel == 8 && pg->header.cupsBitsPerColor == 8)
        km_rotate180(pg->pixels, pg->header.cupsBytesPerLine, pg->header.cupsHeight);
      if (!cupsRasterWriteHeader2(ras, &pg->header) ||
          cupsRasterWritePixels(ras, pg->pixels, (unsigned)pg->size) != (unsigned)pg->size)
        break;
    }
    cupsRasterClose(ras);
    ras = NULL;
    if (i == j->count)
      ok = km_filter_raster_file(rasname, j->options, device);
  }

  if (ras)
    cupsRasterClose(ras);
  if (rasfd >= 0)
    close(rasfd);
  unlink(rasname);

  for (i = 0; i < j->count; i ++)
    free(j->pages[i].pixels);
  free(j->pages);
  free(j);
  papplJobSetData(job, NULL);
  km_usb_close();
  KM_LOG("end job %d, %u pages, ok=%d", papplJobGetID(job), i, ok);
  return (ok);
}

/* Run a CUPS filter with the prepared PPD. */
static bool
km_run_filter(const char *prog, const char *opts, const char *infile,
              const char *outfile, bool file_arg,
              const char *content_type, const char *final_type)
{
  pid_t pid = fork();
  int status = 0;
  const char *base = strrchr(prog, '/');

  base = base ? base + 1 : prog;
  if (pid < 0)
    return (false);
  if (pid == 0)
  {
    int inf = open(infile, O_RDONLY);
    int outf = open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (inf < 0 || outf < 0)
      _exit(127);
    dup2(inf, STDIN_FILENO);
    dup2(outf, STDOUT_FILENO);
    setenv("PPD", g_ppd, 1);
    setenv("CONTENT_TYPE", content_type, 1);
    setenv("FINAL_CONTENT_TYPE", final_type, 1);
    setenv("CUPS_SERVERROOT", "/etc/cups", 1);
    setenv("CUPS_DATADIR", "/usr/share/cups", 1);
    if (file_arg)
      execl(prog, base, "1", "km225", "km225-pappl", "1", opts, infile, (char *)NULL);
    else
      execl(prog, base, "1", "km225", "km225-pappl", "1", opts, (char *)NULL);
    _exit(127);
  }
  if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
  {
    KM_LOG("%s exited with status %d", base,
           WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return (false);
  }
  return (true);
}

/* Run the whole multi-page raster through the vendor filter in one job. */
static bool
km_filter_raster_file(const char *rasname, const char *opts, pappl_device_t *device)
{
  char prnname[] = "/var/tmp/km225prn-XXXXXX";
  int prnfd = mkstemp(prnname);
  bool ok = false;

  if (prnfd < 0)
    return (false);
  if (!km_run_filter(g_filter, opts, rasname, prnname, true, "", ""))
    goto done;

  {
    unsigned char buf[65536];
    ssize_t n;
    size_t total = 0;
    lseek(prnfd, 0, SEEK_SET);
    while ((n = read(prnfd, buf, sizeof(buf))) > 0)
    {
      if (!km_write_out(device, buf, (size_t)n))
        goto done;
      total += (size_t)n;
    }
    if (n < 0)
      goto done;
    KM_LOG("filter wrote %zu bytes of GDI for the whole job", total);
  }
  usleep(400000);
  ok = true;

done:
  close(prnfd);
  unlink(prnname);
  return (ok);
}

/* Run one page through the vendor filter and write its stream to the device. */
static bool
km_encode_page(const char *opts, pappl_device_t *device,
               cups_page_header2_t *h, unsigned char *pixels, size_t size,
               unsigned page_no, bool duplex)
{
  char rasname[] = "/var/tmp/km225ras-XXXXXX";
  char prnname[] = "/var/tmp/km225prn-XXXXXX";
  int rasfd = -1, prnfd = -1;
  cups_raster_t *ras = NULL;
  bool ok = false;

  if (duplex && page_no % 2 == 0 &&
      h->cupsBitsPerPixel == 8 && h->cupsBitsPerColor == 8)
    km_rotate180(pixels, h->cupsBytesPerLine, h->cupsHeight);

  rasfd = mkstemp(rasname);
  prnfd = mkstemp(prnname);
  if (rasfd < 0 || prnfd < 0)
    goto done;
  ras = cupsRasterOpen(rasfd, CUPS_RASTER_WRITE);
  if (!ras || !cupsRasterWriteHeader2(ras, h) ||
      cupsRasterWritePixels(ras, pixels, (unsigned)size) != (unsigned)size)
    goto done;
  cupsRasterClose(ras);
  ras = NULL;
  lseek(rasfd, 0, SEEK_SET);

  if (!km_run_filter(g_filter, opts, rasname, prnname, true, "", ""))
    goto done;

  {
    unsigned char buf[65536];
    ssize_t n;
    size_t total = 0;
    lseek(prnfd, 0, SEEK_SET);
    while ((n = read(prnfd, buf, sizeof(buf))) > 0)
    {
      if (!km_write_out(device, buf, (size_t)n))
        goto done;
      total += (size_t)n;
    }
    if (n < 0)
      goto done;
    KM_LOG("page %u encoded, wrote %zu bytes", page_no, total);
  }
  usleep(400000);	/* let the printer finish this sheet */
  ok = true;

done:
  if (ras)
    cupsRasterClose(ras);
  if (rasfd >= 0) close(rasfd);
  if (prnfd >= 0) close(prnfd);
  unlink(rasname);
  unlink(prnname);
  return (ok);
}

/* Raw PDF print callback: PDF -> CUPS raster -> vendor GDI -> device. */
static bool
km_printfile(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device)
{
  const char *src = papplJobGetFilename(job);
  char pdf2[] = "/var/tmp/km225pdf-XXXXXX";
  char rasname[] = "/var/tmp/km225ras-XXXXXX";
  char opts[2048];
  const char *sides = "one-sided";
  const char *duplex_opt = "Duplex=None";
  bool duplex;
  bool short_edge;
  int rasfd;
  cups_raster_t *ras = NULL;
  unsigned page = 0;
  bool ok = false;

  KM_LOG("printfile entered (getfilename=%s)", src ? src : "(null)");
  if (!km_usb_open())
    return (false);
  if (!src)
  {
    char jobfile[1024];
    int fd = papplJobOpenFile(job, jobfile, sizeof(jobfile), NULL, "pdf", "r");
    if (fd < 0)
    {
      KM_LOG("cannot open job file: %s", strerror(errno));
      return (false);
    }
    close(fd);
    src = jobfile;
  }
  duplex = options->sides != PAPPL_SIDES_ONE_SIDED;
  short_edge = options->sides == PAPPL_SIDES_TWO_SIDED_SHORT_EDGE;
  if (options->sides == PAPPL_SIDES_TWO_SIDED_LONG_EDGE)
  {
    sides = "two-sided-long-edge";
    duplex_opt = "Duplex=DuplexNoTumble";
  }
  else if (options->sides == PAPPL_SIDES_TWO_SIDED_SHORT_EDGE)
  {
    sides = "two-sided-short-edge";
    duplex_opt = "Duplex=DuplexTumble";
  }
  snprintf(opts, sizeof(opts),
           "PageSize=%s media=%s %s sides=%s ColorModel=Gray "
           "Resolution=%dx%dDPI Duplexer=true back-side-orientation=Normal",
           options->media.size_name[0] ? options->media.size_name : "iso_a4_210x297mm",
           options->media.size_name[0] ? options->media.size_name : "iso_a4_210x297mm",
           duplex_opt,
           sides,
           options->printer_resolution[0] ? options->printer_resolution[0] : 600,
           options->printer_resolution[1] ? options->printer_resolution[1] : 600);

  KM_LOG("options: %s", opts);
  if (mkstemp(pdf2) < 0 || mkstemp(rasname) < 0)
  {
    KM_LOG("mkstemp failed: %s", strerror(errno));
    goto done;
  }
  KM_LOG("printfile %s, options %s", src, opts);

  if (!km_run_filter("/usr/lib/cups/filter/pdftopdf", opts, src, pdf2, true,
                     "application/pdf", "application/vnd.cups-pdf"))
    goto done;
  if (!km_run_filter("/usr/lib/cups/filter/pdftoraster", opts, pdf2, rasname, false,
                     "application/vnd.cups-pdf", "application/vnd.cups-raster"))
    goto done;

  /* Rotate even pages, then send ALL pages to the filter in one job. */
  {
    char rotname[] = "/var/tmp/km225ras-XXXXXX";
    int rotfd = mkstemp(rotname);
    cups_raster_t *out = NULL;

    rasfd = open(rasname, O_RDONLY);
    if (rotfd < 0 || rasfd < 0 ||
        !(ras = cupsRasterOpen(rasfd, CUPS_RASTER_READ)) ||
        !(out = cupsRasterOpen(rotfd, CUPS_RASTER_WRITE)))
      goto done;

    while (true)
    {
      cups_page_header2_t h;
      size_t size;
      unsigned char *pixels;

      memset(&h, 0, sizeof(h));
      if (!cupsRasterReadHeader2(ras, &h))
        break;
      page ++;
      size = (size_t)h.cupsBytesPerLine * h.cupsHeight;
      pixels = (unsigned char *)malloc(size);
      if (!pixels)
        goto done;
      if (cupsRasterReadPixels(ras, pixels, (unsigned)size) != (unsigned)size)
      {
        free(pixels);
        goto done;
      }
      if (duplex && !short_edge && page % 2 == 0 &&
          h.cupsBitsPerPixel == 8 && h.cupsBitsPerColor == 8)
        km_rotate180(pixels, h.cupsBytesPerLine, h.cupsHeight);
      if (!cupsRasterWriteHeader2(out, &h) ||
          cupsRasterWritePixels(out, pixels, (unsigned)size) != (unsigned)size)
      {
        free(pixels);
        goto done;
      }
      free(pixels);
    }
    cupsRasterClose(ras);
    ras = NULL;
    cupsRasterClose(out);
    out = NULL;
    ok = km_filter_raster_file(rotname, opts, device);
    KM_LOG("printfile done, %u pages", page);
    papplJobSetImpressionsCompleted(job, (int)page);
    close(rotfd);
    unlink(rotname);
  }

done:
  if (ras)
    cupsRasterClose(ras);
  km_usb_close();
  unlink(pdf2);
  unlink(rasname);
  return (ok);
}

/* This is a localhost-only appliance queue: allow all local clients. */
static http_status_t
km_auth_cb(pappl_client_t *client, const char *group, gid_t groupid, void *cbdata)
{
  (void)client;
  (void)group;
  (void)groupid;
  (void)cbdata;
  return (HTTP_STATUS_CONTINUE);
}

static pappl_system_t *
system_cb(int num_options, cups_option_t *options, void *data)
{
  pappl_system_t *system;

  (void)num_options;
  (void)options;
  (void)data;

  system = papplSystemCreate(PAPPL_SOPTIONS_MULTI_QUEUE |
                             PAPPL_SOPTIONS_WEB_INTERFACE |
                             PAPPL_SOPTIONS_RAW_SOCKET |
                             PAPPL_SOPTIONS_DNSSD_HOST,
                             "km225-pappl", 8002, NULL, NULL, NULL,
                             PAPPL_LOGLEVEL_DEBUG, "-", false);
  if (system)
  {
    papplSystemSetAuthCallback(system, NULL, km_auth_cb, NULL);
    papplSystemSetPrinterDrivers(system, 1, drivers, autoadd_cb, NULL,
                                 driver_cb, NULL);
    /* papplSystemCreate() does not bind TCP ports; add one explicitly. */
    papplSystemAddListeners(system, "localhost");
  }
  return (system);
}

int
main(int argc, char *argv[])
{
  g_filter = getenv("KM225_FILTER");
  g_ppd    = getenv("KM225_PPD");
  g_driver = getenv("KM225_DRIVER_DIR");

  if (!g_filter)
    g_filter = "/usr/local/share/km225-driver/Filters/245igdirf";
  if (!g_ppd)
    g_ppd = "/var/cache/km225-pappl/driver.ppd";
  if (!g_driver)
    g_driver = "/usr/local/share/km225-driver";

  KM_LOG("starting version %s", VERSION);

  /* Fill in the raster callbacks that driver_cb installs. */
  drivers[0].extension = NULL;

  return (papplMainloop(argc, argv, VERSION, NULL, 1, drivers,
                        autoadd_cb, driver_cb, NULL, NULL, system_cb,
                        NULL, NULL));
}
