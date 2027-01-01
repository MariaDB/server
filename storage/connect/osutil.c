/* Copyright (c) 2013, 2026, MariaDB plc. */
#include "my_global.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "osutil.h"
#include "m_string.h"

#ifdef _WIN32
my_bool CloseFileHandle(HANDLE h) 
  {
  return !CloseHandle(h);
  } /* end of CloseFileHandle */

#else  /* UNIX */
/* code to handle Linux and Solaris */
#include <unistd.h>
#include <sys/stat.h>
#include <ctype.h>
#include <fcntl.h>
#include <pwd.h>

extern FILE *debug;

/***********************************************************************/
/*  Define some functions not existing in the UNIX library.            */
/***********************************************************************/
PSZ strupr(PSZ p)
  {
  register int i;

  for (i = 0; p[i]; i++)
    p[i] = toupper(p[i]);

  return (p);
  } /* end of strupr */

PSZ strlwr(PSZ p)
  {
  register int i;

  for (i = 0; p[i]; i++)
    p[i] = tolower(p[i]);

  return (p);
  } /* end of strlwr */

/***********************************************************************/
/*  Define the splitpath function not existing in the UNIX library.    */
/***********************************************************************/
void _splitpath(LPCSTR name, LPSTR drive, LPSTR dir, LPSTR fn, LPSTR ft)
  {
  LPCSTR p2, p = name;

#ifdef DEBTRACE
 htrc("SplitPath: name=%s [%s (%d)]\n", 
   XSTR(name), XSTR(__FILE__), __LINE__);
#endif

  if (drive) *drive = '\0';
  if (dir) *dir = '\0';
  if (fn) *fn = '\0';
  if (ft) *ft = '\0';

  if ((p2 = strrchr(p, '/'))) {
    p2++;
    if (dir) strmake(dir, p, MY_MIN(p2 - p, _MAX_DIR - 1));
    p = p2;
    } /* endif p2 */

  if ((p2 = strrchr(p, '.'))) {
    if (fn) strmake(fn, p, MY_MIN(p2 - p, _MAX_FNAME - 1));
    if (ft) strmake(ft, p2, _MAX_EXT - 1);
  } else
    if (fn) strmake(fn, p, _MAX_FNAME - 1);

#ifdef DEBTRACE
 htrc("SplitPath: name=%s drive=%s dir=%s filename=%s type=%s [%s(%d)]\n",
  XSTR(name), XSTR(drive), XSTR(dir), XSTR(fn), XSTR(ft), __FILE__, __LINE__);
#endif
  } /* end of _splitpath */

/***********************************************************************/
/*  Define the makepath function not existing in the UNIX library.     */
/*  The result is empty if it is longer than _MAX_PATH - 1.            */
/***********************************************************************/
void _makepath(LPSTR name, LPCSTR drive __attribute__((unused)), LPCSTR dir, LPCSTR fn, LPCSTR ft)
  {
  size_t n = (dir) ? strlen(dir) : 0;

  if (!name)
    return;

  if (snprintf(name, _MAX_PATH, "%s%s%s%s%s", (n) ? dir : "",
               (n && dir[n-1] != '/') ? "/" : "", (fn) ? fn : "",
               (ft && *ft && *ft != '.') ? "." : "",
               (ft) ? ft : "") >= _MAX_PATH)
    *name = '\0';

  } /* end of _makepath */

my_bool CloseFileHandle(HANDLE h) 
  {
  return (close(h)) ? TRUE : FALSE;
  }  /* end of CloseFileHandle */

int GetLastError() 
  {
  return errno;
  }  /* end of GetLastError */

unsigned long _filelength(int fd) 
  {
  struct stat st;

  if (fd == -1)
    return 0;

  if (fstat(fd, &st) != 0)
    return 0;

  return st.st_size;
  }  /* end of _filelength */

/***********************************************************************/
/*  Returns NULL if the full path is longer than maxLength - 1.        */
/***********************************************************************/
char *_fullpath(char *absPath, const char *relPath, size_t maxLength)
  {
  // Fixme
  char  *p;
  size_t len;

  if ( *relPath == '\\' || *relPath == '/' ) {
    len = snprintf(absPath, maxLength, "%s", relPath);
  } else if (*relPath == '~') {
    // get the path to the home directory
    struct passwd *pw = getpwuid(getuid());
    const char    *homedir = pw ? pw->pw_dir : NULL;

    if (homedir)
      len = snprintf(absPath, maxLength, "%s%s", homedir, relPath + 1);
    else
      len = snprintf(absPath, maxLength, "%s", relPath);
        
  } else {
    char buff[_MAX_PATH];

    p= getcwd(buff, _MAX_PATH);
    assert(p);
    len = snprintf(absPath, maxLength, "%s/%s", buff, relPath);
  }  /* endif's relPath */

  if (len >= maxLength)
    return NULL;

  p = absPath;

  for(; *p; p++)
    if (*p == '\\')
      *p = '/';

  return absPath;
  }  /* end of _fullpath */

BOOL MessageBeep(uint i __attribute__((unused)))
  {
  // Fixme
  return TRUE;
  } /* end of MessageBeep */

#endif  // UNIX
