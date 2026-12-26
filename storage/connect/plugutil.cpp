/************** PlugUtil C Program Source Code File (.C) ***************/
/*                                                                     */
/* PROGRAM NAME: PLUGUTIL                                              */
/* -------------                                                       */
/*  Version 3.1                                                        */
/*                                                                     */
/* COPYRIGHT:                                                          */
/* ----------                                                          */
/*  (C) Copyright to the author Olivier BERTRAND          1993-2020    */
/*  (C) Copyright MariaDB plc                             2026         */
/*                                                                     */
/* WHAT THIS PROGRAM DOES:                                             */
/* -----------------------                                             */
/*  This program are initialization and utility Plug routines.         */
/*                                                                     */
/* WHAT YOU NEED TO COMPILE THIS PROGRAM:                              */
/* --------------------------------------                              */
/*                                                                     */
/*  REQUIRED FILES:                                                    */
/*  ---------------                                                    */
/*  See Readme.C for a list and description of required SYSTEM files.  */
/*                                                                     */
/*    PLUG.C          - Source code                                    */
/*    GLOBAL.H        - Global declaration file                        */
/*    OPTION.H        - Option declaration file                        */
/*                                                                     */
/*  REQUIRED LIBRARIES:                                                */
/*  -------------------                                                */
/*                                                                     */
/*    OS2.LIB        - OS2 libray                                      */
/*    LLIBCE.LIB     - Protect mode/standard combined large model C    */
/*                     library                                         */
/*                                                                     */
/*  REQUIRED PROGRAMS:                                                 */
/*  ------------------                                                 */
/*                                                                     */
/*    IBM C Compiler                                                   */
/*    IBM Linker                                                       */
/*                                                                     */
/***********************************************************************/

/***********************************************************************/
/*                                                                     */
/*  Include relevant MariaDB header file.                              */
/*                                                                     */
/***********************************************************************/
#include "my_global.h"
#if defined(_WIN32)
//#include <windows.h>
#else
#if defined(UNIX) || defined(UNIV_LINUX)
#include <errno.h>
#include <unistd.h>
//#define __stdcall
#else
#include <dir.h>
#endif
#include <stdarg.h>
#endif

#if defined(WIN)
#include <alloc.h>
#endif
#include <errno.h>                  /* definitions of ERANGE ENOMEM    */
#if !defined(UNIX) && !defined(UNIV_LINUX)
#include <direct.h>                 /* Directory management library    */
#endif

/***********************************************************************/
/*                                                                     */
/*  Include application header files                                   */
/*                                                                     */
/*  global.h     is header containing all global declarations.         */
/*                                                                     */
/***********************************************************************/
#define STORAGE                     /* Initialize global variables     */

#include "my_sys.h"
#include "m_string.h"
#include "osutil.h"
#include "global.h"
#include "plgdbsem.h"
#if defined(NEWMSG)
#include "rcmsg.h"
#endif   // NEWMSG

#if defined(_WIN32)
extern HINSTANCE s_hModule;                   /* Saved module handle    */
#endif   // _WIN32

#if defined(XMSG)
extern char *msg_path;
char *msglang(void);
#endif   // XMSG

/***********************************************************************/
/*                Local Definitions and static variables               */
/***********************************************************************/
typedef struct {
  ushort Segsize;
  ushort Size;
} AREASIZE;

ACTIVITY defActivity = {            /* Describes activity and language */
  NULL,                             /* Points to user work area(s)     */
 "Unknown"};                        /* Application name                */

#if defined(XMSG) || defined(NEWMSG)
  static char stmsg[200];
#endif   // XMSG  ||         NEWMSG

#if defined(UNIX) || defined(UNIV_LINUX)
#include "rcmsg.h"
#endif   // UNIX

/**************************************************************************/
/*  Conditional tracing output function.                                  */
/**************************************************************************/
void xtrc(uint x, char const *fmt, ...)
{
	if (GetTraceValue() & x) {
		va_list ap;
		va_start(ap, fmt);

		vfprintf(stderr, fmt, ap);
		va_end(ap);
	} // endif x

} // end of xtrc

/**************************************************************************/
/*  Tracing output function.                                              */
/**************************************************************************/
void htrc(char const* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);

	vfprintf(stderr, fmt, ap);
	va_end(ap);
} // end of htrc

/***********************************************************************/
/*  Plug initialization routine.                                       */
/*  Language points on initial language name and eventual path.        */
/*  Return value is the pointer to the Global structure.               */
/***********************************************************************/
PGLOBAL PlugInit(LPCSTR Language, size_t worksize)
{
	PGLOBAL g;

	if (trace(2))
		htrc("PlugInit: Language='%-.256s'\n",
			((!Language) ? "Null" : (char*)Language));

	try {
		g = new GLOBAL;
	} catch (...) {
		fprintf(stderr, MSG(GLOBAL_ERROR), (int)sizeof(GLOBAL));
		return NULL;
	} // end try/catch

	g->Sarea = NULL;
	g->Sarea_Size = 0;
	g->Createas = false;
	g->Alchecked = 0;
	g->Mrr = 0;
	g->Activityp = NULL;
	g->Xchk = NULL;
	g->N = 0;
	g->More = 0;
	g->Saved_Size = 0;
	g->Serbuf = NULL;
	g->Owner = NULL;
	strcpy(g->Message, "");

	/*******************************************************************/
	/*  Allocate the main work segment.                                */
	/*******************************************************************/
	if (worksize && AllocSarea(g, worksize)) {
		char errmsg[MAX_STR];
		snprintf(errmsg, sizeof(errmsg) - 1, MSG(WORK_AREA), g->Message);
		strmake(g->Message, errmsg, sizeof(g->Message) - 1);
	} // endif Sarea

	g->jump_level = -1;   /* New setting to allow recursive call of Plug */
	return(g);
} /* end of PlugInit */

/***********************************************************************/
/*  Make a separate work area for g. If this fails, set the message in */
/*  g and return NULL.                                                 */
/***********************************************************************/
PGLOBAL PlugNewArea(PGLOBAL g, size_t worksize)
{
	PGLOBAL ng = PlugInit(NULL, worksize);

	if (!ng)
		snprintf(g->Message, sizeof(g->Message), MSG(MALLOC_ERROR), "new");
	else if (!ng->Sarea) {
		snprintf(g->Message, sizeof(g->Message), "%s", ng->Message);
		ng = PlugExit(ng);
	} else
		ng->Owner = g;

	return ng;
} // end of PlugNewArea

/***********************************************************************/
/*  PlugCleanSarea: zero the work area past its pool header, so that   */
/*  padding of structures allocated there is initialized when they are */
/*  written to a file as is.                                           */
/***********************************************************************/
void PlugCleanSarea(PGLOBAL g)
{
	constexpr size_t skip= sizeof(POOLHEADER);
	memset((char*)g->Sarea + skip, 0, g->Sarea_Size - skip);
} /* end of PlugCleanSarea */

/***********************************************************************/
/*  PlugExit: Terminate Plug operations.                               */
/***********************************************************************/
PGLOBAL PlugExit(PGLOBAL g)
{
	if (g) {
		PDBUSER dup = PlgGetUser(g);

		if (dup)
			free(dup);

		FreeSarea(g);
		delete g;
	}	// endif g

  return NULL;
} // end of PlugExit

/***********************************************************************/
/*  Remove the file type from a file name.                             */
/*  The size of pBuff must be _MAX_PATH, it can be the same as FileName.*/
/***********************************************************************/
LPSTR PlugRemoveType(LPSTR pBuff, LPCSTR FileName)
{
  size_t len = fn_ext2(FileName) - FileName;

  set_if_smaller(len, _MAX_PATH - 1);
  memmove(pBuff, FileName, len);
  pBuff[len] = '\0';

  if (trace(2))
    htrc("buff='%-.256s'\n", pBuff);

  return pBuff;
} // end of PlugRemoveType

BOOL PlugIsAbsolutePath(LPCSTR path)
{
#if defined(_WIN32)
  return ((path[0] >= 'a' && path[0] <= 'z') ||
          (path[0] >= 'A' && path[0] <= 'Z')) && path[1] == ':';
#else
  return path[0] == '/';
#endif
}

/***********************************************************************/
/*  Check whether the directory part of a file name starts with a      */
/*  slash. On Unix it is a backslash, that _fullpath converts, because */
/*  names that start with a slash are absolute paths.                  */
/***********************************************************************/
static bool IsRootedPath(LPCSTR path)
{
#if defined(_WIN32)
  return *path == '/' || *path == '\\';
#else
  return *path == '\\' && strchr(path, '/');
#endif
} // end of IsRootedPath

/***********************************************************************/
/*  Set the full path of a file relatively to a given path.            */
/*  The size of pBuff must be _MAX_PATH, it can be the same buffer as  */
/*  FileName. pBuff is set to an empty string if the path is too long. */
/***********************************************************************/
LPCSTR PlugSetPath(LPSTR pBuff, LPCSTR prefix, LPCSTR FileName, LPCSTR defpath)
{
  char newname[_MAX_PATH];
  int  len;
  bool full = true;

	if (trace(2))
		htrc("prefix=%-.256s fn=%-.256s path=%-.256s\n", prefix, FileName, defpath);

	// A path that does not fit is left empty, so that opening it fails.
	// An empty name stays empty, it does not become the directory
	if (!*FileName || strlen(FileName) >= _MAX_PATH ||
	    (defpath && strlen(defpath) >= _MAX_PATH - 1))
	{
		*pBuff= 0;
		return pBuff;
	}

  if (!strncmp(FileName, "//", 2) || !strncmp(FileName, "\\\\", 2) ||
      PlugIsAbsolutePath(FileName))
  {
    if (pBuff != FileName)
      strcpy(pBuff, FileName);       // Remote file or absolute path
    return pBuff;
  } // endif

#if !defined(_WIN32)
  if (*FileName == '~')
    len = snprintf(newname, sizeof(newname), "%s", FileName);
  else
#endif   // !_WIN32
  if (prefix && strcmp(prefix, ".") && !PlugIsAbsolutePath(defpath)) {
    len = snprintf(newname, sizeof(newname), "%s%s%s",
                   prefix, defpath, FileName);
    full = false;
  } else if (IsRootedPath(FileName)) {
    // Only the drive is taken from defpath
    bool drive = IF_WIN(defpath && PlugIsAbsolutePath(defpath), false);

    len = snprintf(newname, sizeof(newname), "%.*s%s",
                   (drive) ? 2 : 0, (drive) ? defpath : "", FileName);
  } else {
    const char *dir = (defpath && *defpath) ? defpath : "./";
    char c = dir[strlen(dir) - 1];

    len = snprintf(newname, sizeof(newname), "%s%s%s",
                   dir, (c != '/' && c != '\\') ? "/" : "", FileName);
  } // endif's

  if (len >= (int)sizeof(newname)) {
    *pBuff = '\0';
    return pBuff;
  } // endif len

  if (trace(2))
    htrc("newname='%-.256s'\n", newname);

  if (!full)
    strcpy(pBuff, newname);
  else if (!_fullpath(pBuff, newname, _MAX_PATH)) {
    *pBuff = '\0';
    return pBuff;
  } // endif's

  if (trace(2))
    htrc("pbuff='%-.256s'\n", pBuff);

  return pBuff;
} // end of PlugSetPath

/***********************************************************************/
/*  Make the name of a file going with the file ofn: its type becomes  */
/*  ftype, after appending _part to its name when part is not NULL.    */
/*  fn has room for _MAX_PATH bytes. Returns true if it cannot fit.   */
/***********************************************************************/
bool PlugMakeName(PGLOBAL g, char *fn, const char *ofn, const char *part,
                  const char *ftype, const char *path)
{
  // The path goes first: a dot file has no name to keep once its type is off
  char full[_MAX_PATH];

  *fn= *full= 0;

  if (ofn)
    PlugSetPath(full, ofn, path);             // left empty if it does not fit

  if (*full) {
    if (part) {
#if defined(_WIN32)
      char drive[_MAX_DRIVE];
#else
      char *drive = NULL;
#endif
      char direc[_MAX_DIR], fname[_MAX_FNAME];

      _splitpath(full, drive, direc, fname, NULL);

      if ((*fname || *direc) && !safe_strcat(fname, sizeof(fname), "_") &&
          !safe_strcat(fname, sizeof(fname), part))
        _makepath(fn, drive, direc, fname, ftype);

    } else {
      PlugRemoveType(fn, full);

      if (*fn && safe_strcat(fn, _MAX_PATH, ftype))
        *fn= 0;

    } // endif part

  } // endif full

  if (!*fn)
    snprintf(g->Message, sizeof(g->Message), "File name too long");

  return !*fn;
} // end of PlugMakeName

#if defined(XMSG)
/***********************************************************************/
/*  PlugGetMessage: get a message from the message file.               */
/***********************************************************************/
char *PlugReadMessage(PGLOBAL g, int mid, char *m)
{
  char  msgfile[_MAX_PATH], msgid[32], buff[256];
  char *msg;
  FILE *mfile = NULL;

//GetPrivateProfileString("Message", msglang, "Message\\english.msg",
//                                   msgfile, _MAX_PATH, plgini);
//strcat(strcat(strcpy(msgfile, msg_path), msglang()), ".msg");
  strcat(strcpy(buff, msglang()), ".msg");
  PlugSetPath(msgfile, NULL, buff, msg_path);

  if (!(mfile = fopen(msgfile, "rt"))) {
    snprintf(stmsg, sizeof(stmsg), "Fail to open message file %s", msgfile);
    goto err;
    } // endif mfile

  for (;;)
    if (!fgets(buff, 256, mfile)) {
      snprintf(stmsg, sizeof(stmsg), "Cannot get message %d %s", mid, SVP(m));
      goto fin;
    } else
      if (atoi(buff) == mid)
        break;

  if (sscanf(buff, " %*d %.31s \"%.255[^\"]", msgid, stmsg) < 2) {
    // Old message file
    if (!sscanf(buff, " %*d \"%.255[^\"]", stmsg)) {
      snprintf(stmsg, sizeof(stmsg), "Bad message file for %d %s", mid, SVP(m));
      goto fin;
    } else
      m = NULL;

    } // endif sscanf

  if (m && strcmp(m, msgid)) {
    // Message file is out of date
    strcpy(stmsg, m);
    goto fin;
    } // endif m

 fin:
  fclose(mfile);

 err:
  if (g) {
    // Called by STEP
    msg = PlugDup(g, stmsg);
  } else // Called by MSG or PlgGetErrorMsg
    msg =  stmsg;

  return msg;
} // end of PlugReadMessage

#elif defined(NEWMSG)
/***********************************************************************/
/*  PlugGetMessage: get a message from the resource string table.      */
/***********************************************************************/
char *PlugGetMessage(PGLOBAL g, int mid)
{
  char *msg;

#if 0 // was !defined(UNIX) && !defined(UNIV_LINUX)
  int   n = LoadString(s_hModule, (uint)mid, (LPTSTR)stmsg, 200);

  if (n == 0) {
    DWORD rc = GetLastError();
    const int BUF_SIZE= 512;
    msg = (char*)PlugSubAlloc(g, NULL, BUF_SIZE);   // Extend buf allocation
    n = snprintf(msg, BUF_SIZE, "Message %d, rc=%d: ", mid, rc);
    FormatMessage(FORMAT_MESSAGE_FLAGS, NULL, rc, 0,
                  (LPTSTR)(msg + n), BUF_SIZE - n, NULL);
    return msg;
    } // endif n

#else  // ALL
  if (!GetRcString(mid, stmsg, 200))
    snprintf(stmsg, sizeof(stmsg) "Message %d not found", mid);
#endif // ALL

  if (g) {
    // Called by STEP
    msg = PlugDup(g, stmsg);
  } else // Called by MSG or PlgGetErrorMsg
    msg =  stmsg;

  return msg;
} // end of PlugGetMessage
#endif     // NEWMSG

#if defined(_WIN32)
/***********************************************************************/
/*  Return the line length of the console screen buffer.               */
/***********************************************************************/
short GetLineLength(PGLOBAL g)
{
  CONSOLE_SCREEN_BUFFER_INFO coninfo;
  HANDLE  hcons = GetStdHandle(STD_OUTPUT_HANDLE);
  BOOL    b = GetConsoleScreenBufferInfo(hcons, &coninfo);

  return (b) ? coninfo.dwSize.X : 0;
} // end of GetLineLength
#endif   // _WIN32

/***********************************************************************/
/*  Program for memory allocation of work and language areas.          */
/***********************************************************************/
bool AllocSarea(PGLOBAL g, size_t size)
{
  /*********************************************************************/
  /*  This is the allocation routine for the WIN32/UNIX/AIX version.   */
  /*********************************************************************/
  if (size < sizeof(POOLHEADER))
    size = sizeof(POOLHEADER);        // An empty but valid area

	if (size > SIZE_T_MAX / 2)				 // A saturated size, see MulSize
		g->Sarea = NULL;
	else
#if defined(_WIN32)
	if (size >= 1048576)			 // 1M
		g->Sarea = VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	else
#endif
		g->Sarea = malloc(size);

	if (!g->Sarea) {
		snprintf(g->Message, sizeof(g->Message), MSG(MALLOC_ERROR), "malloc");
		g->Sarea_Size = 0;
	}	else {
    g->Sarea_Size = size;
    PlugSubSet(g->Sarea, size);
  } // endif Sarea

#if defined(DEVELOPMENT)
	if (true) {
#else
	if (trace(8)) {
#endif
    if (g->Sarea) {
      htrc("Work area of %zd allocated at %p\n", size, g->Sarea);
    } else
      htrc("SareaAlloc: %-.256s\n", g->Message);

  } // endif trace

  return (!g->Sarea);
} // end of AllocSarea

/***********************************************************************/
/*  Program for memory freeing the work area.                          */
/***********************************************************************/
void FreeSarea(PGLOBAL g)
{
	if (g->Sarea) {
#if defined(_WIN32)
		if (g->Sarea_Size >= 1048576)			 // 1M
			VirtualFree(g->Sarea, 0, MEM_RELEASE);
		else
#endif
			free(g->Sarea);

#if defined(DEVELOPMENT)
		if (true)
#else
		if (trace(8))
#endif
			htrc("Freeing Sarea at %p size = %zd\n", g->Sarea, g->Sarea_Size);

		g->Sarea = NULL;
		g->Sarea_Size = 0;
	} // endif Sarea

	free(g->Serbuf);
	g->Serbuf = NULL;
	return;
} // end of FreeSarea

/***********************************************************************/
/*  Replace the work area. If this fails the old one is kept.          */
/***********************************************************************/
bool ResizeSarea(PGLOBAL g, size_t size)
{
	void  *oldarea = g->Sarea, *newarea;
	size_t oldsize = g->Sarea_Size, newsize;
	bool   rc = AllocSarea(g, size);

	newarea = g->Sarea;
	newsize = g->Sarea_Size;
	g->Sarea = oldarea;
	g->Sarea_Size = oldsize;

	if (!rc) {
		FreeSarea(g);
		g->Sarea = newarea;
		g->Sarea_Size = newsize;
	} // endif rc

	return rc;
} // end of ResizeSarea

/***********************************************************************/
/*  Program for SubSet initialization of memory pools.                 */
/*  Returns TRUE if there is no room for the pool header.              */
/***********************************************************************/
BOOL PlugSubSet(void *memp, size_t size)
{
  PPOOLHEADER pph = (PPOOLHEADER)memp;

  if (!pph || size < sizeof(POOLHEADER))
    return TRUE;

  pph->To_Free = (size_t)sizeof(POOLHEADER);
  pph->FreeBlk = size - pph->To_Free;
  return FALSE;
} /* end of PlugSubSet */

/***********************************************************************/
/*  Set the error message. For a separate area, g is not where the     */
/*  handler looks for it.                                              */
/***********************************************************************/
void PlugAreaFull(PGLOBAL g, size_t size, PPOOLHEADER pph)
{
  snprintf(g->Message, sizeof(g->Message),
    "Not enough memory in Work area for request of %zu (used=%zu free=%zu)",
    size, pph->To_Free, pph->FreeBlk);

  if (trace(1))
    htrc("%s\n", g->Message);

  if (g->Owner)
    strcpy(g->Owner->Message, g->Message);

} /* end of PlugAreaFull */

/***********************************************************************/
/*  Use it to export a function that do throwing.                      */
/***********************************************************************/
static void *DoThrow(int n)
{
	throw n;
} /* end of DoThrow */

/***********************************************************************/
/*  Program for sub-allocating one item in a storage area.             */
/*  The simple way things are done here is based on the fact           */
/*  that no freeing of suballocated blocks is permitted in CONNECT.    */
/***********************************************************************/
void *PlugSubAlloc(PGLOBAL g, void *memp, size_t size)
{
	PPOOLHEADER pph;                           /* Points on area header. */
	size_t      req = size;

  if (!memp)
    /*******************************************************************/
    /*  Allocation is to be done in the Sarea.                         */
    /*******************************************************************/
    memp = g->Sarea;

  size = ROUNDUP_TO_8(size);      /* Round up size to multiple of 8 */
  pph = (PPOOLHEADER)memp;

  if (trace(16))
    htrc("SubAlloc in %p size=%zd used=%zd free=%zd\n",
          memp, size, pph->To_Free, pph->FreeBlk);

  /* size < req if rounding up wrapped around */
  if (size > pph->FreeBlk || size < req) {   /* Not enough memory left in pool */
    PlugAreaFull(g, (size < req) ? req : size, pph);
    DoThrow(1234);
  } /* endif size OS32 code */

  /*********************************************************************/
  /*  Do the suballocation the simplest way.                           */
  /*********************************************************************/
  memp = MakePtr(memp, pph->To_Free); /* Points to suballocated block  */
  pph->To_Free += size;               /* New offset of pool free block */
  pph->FreeBlk -= size;               /* New size   of pool free block */

  if (trace(16))
    htrc("Done memp=%p used=%zd free=%zd\n",
          memp, pph->To_Free, pph->FreeBlk);

  return (memp);
} /* end of PlugSubAlloc */

/***********************************************************************/
/*  Return the number of bytes still free (unreserved) in a pool.      */
/***********************************************************************/
size_t PlugSubAllocLeft(PGLOBAL g, void *memp)
{
  PPOOLHEADER pph = (PPOOLHEADER)((memp) ? memp : g->Sarea);

  return pph->FreeBlk;
} /* end of PlugSubAllocLeft */

/***********************************************************************/
/*  Program for sub-allocating and copying a string in a storage area. */
/***********************************************************************/
char *PlugDup(PGLOBAL g, const char *str)
{
  if (str) {
    char *sm = (char*)PlugSubAlloc(g, NULL, strlen(str) + 1);

    snprintf(sm, strlen(str) + 1, "%s", str);
    return sm;
  } else
    return NULL;

} // end of PlugDup

/***********************************************************************/
/*  Print a column name or path at pos inside the buffer of size sz.   */
/*  Return true with g->Message set if the result does not fit.        */
/***********************************************************************/
bool PlugFmtName(PGLOBAL g, char *buf, size_t sz, char *pos,
                 const char *format, ...)
{
  va_list ap;
  size_t  room = buf + sz - pos;
  int     n;

  va_start(ap, format);
  n = vsnprintf(pos, room, format, ap);
  va_end(ap);

  if (n < 0 || (size_t)n >= room) {
    snprintf(g->Message, sizeof(g->Message),
             "Column name or path too long: %s", buf);
    return true;
  } // endif n

  return false;
} // end of PlugFmtName

/*************************************************************************/
/* This routine makes a pointer from an offset to a memory pointer.      */
/*************************************************************************/
void* MakePtr(void* memp, size_t offset)
{
  // return ((offset == 0) ? NULL : &((char*)memp)[offset]);
  return (!offset) ? NULL : (char *)memp + offset;
} /* end of MakePtr */

/*************************************************************************/
/* This routine makes an offset from a pointer new format.               */
/*************************************************************************/
size_t MakeOff(void* memp, void* ptr)
{
  if (ptr) {
#if defined(_DEBUG) || defined(DEVELOPMENT)
    if (ptr <= memp) {
      fprintf(stderr, "ptr %p <= memp %p", ptr, memp);
      DoThrow(999);
    } // endif ptr
#endif   // _DEBUG  ||         DEVELOPMENT
    return (size_t)(((char*)ptr) - ((char*)memp));
  } else
    return 0;

} /* end of MakeOff */

/*---------------------- End of PLUGUTIL program ------------------------*/
