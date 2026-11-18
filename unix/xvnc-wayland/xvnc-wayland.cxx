/* Copyright 2026 The TigerVNC Wayland-mode fork contributors
 * Copyright (C) 2002-2005 RealVNC Ltd.  All Rights Reserved.
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

/*
 * Xvnc-wayland: the Wayland mode of Xvnc ("Xvnc --wayland").
 *
 * A persistent virtual Wayland display (a small wlroots compositor)
 * with TigerVNC's VNC server built in, mirroring what Xvnc does for
 * X11. It is normally started through "Xvnc --wayland", which execs
 * this program with the remaining arguments.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <list>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <core/Configuration.h>
#include <core/Exception.h>
#include <core/Logger_stdio.h>
#include <core/Logger_syslog.h>
#include <core/LogWriter.h>
#include <core/Timer.h>
#include "i18n.h"

#include <rdr/FdOutStream.h>

#include <rfb/PixelFormat.h>
#include <rfb/VNCServerST.h>

#include <network/TcpSocket.h>
#include <network/UnixSocket.h>

#include "WaylandServerDesktop.h"
#include "ControlSocket.h"
#include "parameters.h"

static core::LogWriter vlog("Main");

static const char* programName;

static int signalPipe[2] = { -1, -1 };
static volatile sig_atomic_t caughtTerm = 0;
static volatile sig_atomic_t caughtChild = 0;

static void termHandler(int /*sig*/)
{
  int saved = errno;
  caughtTerm = 1;
  if (signalPipe[1] != -1)
    (void)!write(signalPipe[1], "t", 1);
  errno = saved;
}

static void childHandler(int /*sig*/)
{
  int saved = errno;
  caughtChild = 1;
  if (signalPipe[1] != -1)
    (void)!write(signalPipe[1], "c", 1);
  errno = saved;
}

// X server options Xvnc accepts that mean nothing in Wayland mode.
// They are ignored with a warning so that existing configurations and
// scripts keep working. The number is how many arguments follow.
static const struct { const char* name; int args; } ignoredXOptions[] = {
  { "-auth", 1 }, { "-fp", 1 }, { "-pn", 0 }, { "-nopn", 0 },
  { "-listen", 1 }, { "-nolisten", 1 }, { "-dpi", 1 }, { "-ac", 0 },
  { "-noreset", 0 }, { "-reset", 0 }, { "-co", 1 }, { "-xkbdir", 1 },
  { "-xkbmap", 1 }, { "-br", 0 }, { "-wr", 0 }, { "-nolock", 0 },
  { "-dumbSched", 0 }, { "-s", 1 }, { "-dpms", 0 }, { "-nocursor", 0 },
  { "-retro", 0 }, { "-tst", 0 }, { "-bs", 0 }, { "+bs", 0 },
  { "-su", 0 }, { "-core", 0 }, { "-terminate", 0 }, { "-once", 0 },
  { "-maxclients", 1 }, { "-audit", 1 }, { "-seat", 1 },
  { "+extension", 1 }, { "-extension", 1 }, { "-iglx", 0 }, { "+iglx", 0 },
};

// ---------------------------------------------------------------- Xauth
//
// wlroots starts Xwayland without an X authority file. Xvnc-wayland
// points wlroots' WLR_XWAYLAND at itself; started that way (argv[0]
// "Xwayland" and TIGERVNC_XWAYLAND_AUTH set) it writes a fresh
// MIT-MAGIC-COOKIE-1 for the display it is given and execs the real
// Xwayland with "-auth". The session gets XAUTHORITY pointing at the
// same file, so only processes that can read it (the user's) connect.

static void putAuthField(std::string& out, const void* data, size_t len)
{
  out += (char)((len >> 8) & 0xff);
  out += (char)(len & 0xff);
  out.append((const char*)data, len);
}

static bool writeXauthority(const char* path, const char* display)
{
  unsigned char cookie[16];
  const char* num = display[0] == ':' ? display + 1 : display;
  char host[256] = "";
  std::string data;
  int fd;

  if (getentropy(cookie, sizeof(cookie)) != 0)
    return false;
  gethostname(host, sizeof(host) - 1);

  static const char name[] = "MIT-MAGIC-COOKIE-1";
  // FamilyLocal (256) with our host name, and FamilyWild (65535)
  const unsigned families[] = { 256, 65535 };
  for (unsigned fam : families) {
    data += (char)(fam >> 8);
    data += (char)(fam & 0xff);
    if (fam == 256)
      putAuthField(data, host, strlen(host));
    else
      putAuthField(data, "", 0);
    putAuthField(data, num, strlen(num));
    putAuthField(data, name, strlen(name));
    putAuthField(data, cookie, sizeof(cookie));
  }

  std::string tmp = std::string(path) + ".tmp";
  fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0)
    return false;
  bool ok = write(fd, data.data(), data.size()) == (ssize_t)data.size();
  ok = (close(fd) == 0) && ok;
  if (!ok || rename(tmp.c_str(), path) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

static void xwaylandWrapper(int argc, char** argv) __attribute__((noreturn));
static void xwaylandWrapper(int argc, char** argv)
{
  const char* authFile = getenv("TIGERVNC_XWAYLAND_AUTH");
  const char* real = getenv("TIGERVNC_XWAYLAND_REAL");
  std::vector<char*> args;

  if (argc < 2 || !writeXauthority(authFile, argv[1])) {
    fprintf(stderr, "Xvnc-wayland: unable to write %s: %s\n", authFile,
            strerror(errno));
    _exit(1);
  }

  args.push_back(argv[0]);
  args.push_back(argv[1]);
  args.push_back((char*)"-auth");
  args.push_back((char*)authFile);
  for (int i = 2; i < argc; i++)
    args.push_back(argv[i]);
  args.push_back(nullptr);

  unsetenv("TIGERVNC_XWAYLAND_AUTH");
  unsetenv("TIGERVNC_XWAYLAND_REAL");
  if (real && *real)
    execv(real, args.data());
#ifdef XWAYLAND_PATH
  else if (XWAYLAND_PATH[0] != '\0')
    execv(XWAYLAND_PATH, args.data());
#endif
  else
    execvp("Xwayland", args.data());
  fprintf(stderr, "Xvnc-wayland: unable to run Xwayland: %s\n",
          strerror(errno));
  _exit(1);
}

static void printVersion(FILE* fp)
{
  fprintf(fp, _("TigerVNC server version %s, built %s\n"),
          PACKAGE_VERSION, BUILD_TIMESTAMP);
  fprintf(fp, _("Wayland mode (wlroots %s)\n"), WLROOTS_VERSION_STR);
}

static void usage()
{
  printVersion(stderr);
  fprintf(stderr,
          _("\n"
            "Usage: %s --wayland [:<display>] [<options>] "
            "[-- <session command> [<args>]]\n"
            "       %s --wayland --version\n"),
          programName, programName);
  fprintf(stderr,
          _("\n"
            ":<display>             display number; selects TCP port "
            "5900+<display> and\n"
            "                       Wayland socket wayland-<display>\n"
            "-geometry WxH          set initial framebuffer size "
            "(default 1024x768)\n"
            "-depth D               set framebuffer depth (8, 15, 16, 24 "
            "or 32)\n"
            "-pixelformat fmt       set pixel format (rgbNNN or bgrNNN)\n"
            "-inetd                 has been launched from inetd\n"
            "-noclipboard           disable clipboard settings modification "
            "via vncconfig\n"
            "-- cmd [args]          run cmd as the desktop session once "
            "the display is\n"
            "                       ready. The display keeps running "
            "when it exits,\n"
            "                       unless ExitWithSession is set\n"
            "\n"
            "X server options that have no meaning here (-auth, -fp, "
            "-dpi, -ac, ...)\n"
            "are accepted with a warning and ignored.\n"));
  fprintf(stderr,
          _("\n"
            "Parameters can be turned on with -<param> or off with -<param>=0\n"
            "Parameters which take a value can be specified as "
            "-<param> <value>\n"
            "Other valid forms are <param>=<value> -<param>=<value> "
            "--<param>=<value>\n"
            "Parameter names are case-insensitive.  The parameters are:\n\n"));
  core::Configuration::listParams(79, 14);
  exit(1);
}

static bool ensureRuntimeDir()
{
  const char* dir = getenv("XDG_RUNTIME_DIR");
  struct stat st;

  if (dir && *dir)
    return true;

  // Same fallback as several toolkits use; must be private to us
  char path[64];
  snprintf(path, sizeof(path), "/tmp/runtime-%u", (unsigned)getuid());
  if (mkdir(path, 0700) != 0 && errno != EEXIST) {
    vlog.error(_("XDG_RUNTIME_DIR is not set and %s cannot be created: %s"),
               path, strerror(errno));
    return false;
  }
  if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != getuid() || (st.st_mode & 077) != 0) {
    vlog.error(_("XDG_RUNTIME_DIR is not set and %s is not a private "
                 "directory owned by us"), path);
    return false;
  }
  vlog.info(_("XDG_RUNTIME_DIR not set, using %s"), path);
  setenv("XDG_RUNTIME_DIR", path, 1);
  return true;
}

static pid_t startSession(const std::vector<char*>& cmd,
                          const char* waylandSocket,
                          const char* xDisplay)
{
  pid_t pid = fork();
  if (pid < 0) {
    vlog.error(_("Failed to start session: %s"), strerror(errno));
    return -1;
  }
  if (pid > 0) {
    setpgid(pid, pid);
    return pid;
  }

  // Child
  if (setpgid(0, 0) != 0) {
    fprintf(stderr, "%s: failed to create session process group: %s\n",
            programName, strerror(errno));
    _exit(1);
  }

  sigset_t set;
  sigemptyset(&set);
  sigprocmask(SIG_SETMASK, &set, nullptr);
  signal(SIGTERM, SIG_DFL);
  signal(SIGINT, SIG_DFL);
  signal(SIGHUP, SIG_DFL);
  signal(SIGCHLD, SIG_DFL);
  signal(SIGPIPE, SIG_DFL);

  setenv("WAYLAND_DISPLAY", waylandSocket, 1);
  unsetenv("WAYLAND_SOCKET");
  if (xDisplay && *xDisplay)
    setenv("DISPLAY", xDisplay, 1);
  else
    unsetenv("DISPLAY");
  setenv("XDG_SESSION_TYPE", "wayland", 1);

  // Our Xwayland wrapper is for our own Xwayland only; a nested
  // compositor must start its own Xwayland the normal way
  const char* realXwayland = getenv("TIGERVNC_XWAYLAND_REAL");
  if (realXwayland && *realXwayland && getenv("TIGERVNC_USER_WLR_XWAYLAND"))
    setenv("WLR_XWAYLAND", realXwayland, 1);
  else if (getenv("TIGERVNC_XWAYLAND_AUTH"))
    unsetenv("WLR_XWAYLAND");
  unsetenv("TIGERVNC_USER_WLR_XWAYLAND");
  if (getenv("TIGERVNC_XWAYLAND_AUTH") && xDisplay && *xDisplay)
    setenv("XAUTHORITY", getenv("TIGERVNC_XWAYLAND_AUTH"), 1);
  unsetenv("TIGERVNC_XWAYLAND_AUTH");
  unsetenv("TIGERVNC_XWAYLAND_REAL");

  std::vector<char*> argv(cmd);
  argv.push_back(nullptr);
  execvp(argv[0], argv.data());
  fprintf(stderr, "%s: failed to execute %s: %s\n", programName,
          argv[0], strerror(errno));
  _exit(127);
}

int main(int argc, char** argv)
{
  int displayNum = 0;
  bool explicitDisplay = false;
  bool noClipboard = false;
  int width = 1024, height = 768;
  int inetdSock = -1;
  std::vector<char*> sessionCmd;
  rfb::PixelFormat nativePF(32, 24, false, true, 255, 255, 255, 16, 8, 0);

  if (argc > 0 && getenv("TIGERVNC_XWAYLAND_AUTH") &&
      strcmp(argv[0], "Xwayland") == 0)
    xwaylandWrapper(argc, argv);

  setlocale(LC_ALL, "");

  core::initStdIOLoggers();
  core::initSyslogLogger();
  core::LogWriter::setLogParams("*:stderr:30");

  programName = argv[0];

  for (int i = 1; i < argc;) {
    int ret;

    if (strcmp(argv[i], "--") == 0) {
      for (i++; i < argc; i++)
        sessionCmd.push_back(argv[i]);
      if (sessionCmd.empty()) {
        fprintf(stderr, _("%s: No session command after '--'\n"),
                programName);
        exit(1);
      }
      break;
    }

    if (argv[i][0] == ':') {
      char* end;
      long n = strtol(argv[i] + 1, &end, 10);
      if (argv[i][1] == '\0' || *end != '\0' || n < 0 || n > 65535 - 5900) {
        fprintf(stderr, _("%s: Invalid display '%s'\n"), programName,
                argv[i]);
        exit(1);
      }
      displayNum = n;
      explicitDisplay = true;
      i++;
      continue;
    }

    if (strcmp(argv[i], "-geometry") == 0) {
      if (i + 1 >= argc ||
          sscanf(argv[i + 1], "%dx%d", &width, &height) != 2 ||
          width < 1 || height < 1 || width > 16384 || height > 16384) {
        fprintf(stderr, _("%s: Invalid geometry '%s'\n"), programName,
                i + 1 < argc ? argv[i + 1] : "");
        exit(1);
      }
      i += 2;
      continue;
    }

    if (strcmp(argv[i], "-depth") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, _("Required argument to %s not specified\n"),
                argv[i]);
        exit(1);
      }
      // Same formats as Xvnc picks for these depths
      static const struct { int depth; const char* fmt; } depths[] = {
        { 8, "rgb332" }, { 15, "rgb555" }, { 16, "rgb565" },
        { 24, "rgb888" }, { 32, "rgb888" },
      };
      bool found = false;
      for (auto& d : depths) {
        if (atoi(argv[i + 1]) == d.depth) {
          nativePF.parse(d.fmt);
          found = true;
        }
      }
      if (!found) {
        fprintf(stderr, _("%s: Depth %s is not supported, use 8, 15, "
                          "16, 24 or 32\n"), programName, argv[i + 1]);
        exit(1);
      }
      i += 2;
      continue;
    }

    if (strcmp(argv[i], "-pixelformat") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, _("Required argument to %s not specified\n"),
                argv[i]);
        exit(1);
      }
      if (!nativePF.parse(argv[i + 1])) {
        fprintf(stderr, _("%s: Invalid pixel format '%s'\n"),
                programName, argv[i + 1]);
        exit(1);
      }
      i += 2;
      continue;
    }

    if (strcmp(argv[i], "-inetd") == 0) {
      if ((inetdSock = fcntl(0, F_DUPFD_CLOEXEC, 3)) == -1) {
        fprintf(stderr, _("Failed to allocate a new file descriptor for "
                          "-inetd: %s\n"), strerror(errno));
        exit(1);
      }
      int nullfd = open("/dev/null", O_RDWR);
      dup2(nullfd, 0);
      dup2(nullfd, 1);
      close(nullfd);
      i++;
      continue;
    }

    if (strcmp(argv[i], "-noclipboard") == 0) {
      noClipboard = true;
      i++;
      continue;
    }

    {
      bool ignored = false;
      for (auto& opt : ignoredXOptions) {
        if (strcmp(argv[i], opt.name) != 0)
          continue;
        if (i + opt.args >= argc) {
          fprintf(stderr, _("Required argument to %s not specified\n"),
                  argv[i]);
          exit(1);
        }
        fprintf(stderr, _("%s: Warning: X server option '%s' has no "
                          "effect in Wayland mode, ignored\n"),
                programName, argv[i]);
        i += 1 + opt.args;
        ignored = true;
        break;
      }
      if (ignored)
        continue;
    }

    if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "-help") == 0 ||
        strcmp(argv[i], "--help") == 0)
      usage();

    if (strcmp(argv[i], "-version") == 0 ||
        strcmp(argv[i], "--version") == 0 ||
        strcmp(argv[i], "-showconfig") == 0) {
      printVersion(stdout);
      return 0;
    }

    ret = core::Configuration::handleParamArg(argc, argv, i);
    if (ret > 0) {
      i += ret;
      continue;
    }

    if (argv[i][0] == '-') {
      fprintf(stderr, _("%s: Unrecognized option '%s'\n"), programName,
              argv[i]);
      fprintf(stderr, _("See '%s --wayland --help' for more "
                        "information.\n"), programName);
      exit(1);
    }

    fprintf(stderr, _("%s: Extra argument '%s'\n"), programName, argv[i]);
    fprintf(stderr, _("See '%s --wayland --help' for more information.\n"),
            programName);
    exit(1);
  }

  allowOverride.setImmutable();

  if (!ensureRuntimeDir())
    return 1;

  std::string socketName = (const char*)waylandDisplay;
  if (socketName.empty()) {
    if (inetdSock != -1 && !explicitDisplay)
      socketName = "wayland-tigervnc-" + std::to_string(getpid());
    else
      socketName = "wayland-" + std::to_string(displayNum);
  }
  if (socketName.find('/') != std::string::npos) {
    vlog.error(_("WaylandDisplay must be a plain socket name"));
    return 1;
  }

  if (pipe2(signalPipe, O_CLOEXEC | O_NONBLOCK) != 0) {
    vlog.error("pipe: %s", strerror(errno));
    return 1;
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = termHandler;
  sigaction(SIGHUP, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  sa.sa_handler = childHandler;
  sa.sa_flags = SA_NOCLDSTOP;
  sigaction(SIGCHLD, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);

  if (xwaylandEnabled && xwaylandAuth) {
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n > 0) {
      self[n] = '\0';
      // Not "wayland-*": tools look for Wayland sockets by that name
      std::string auth = std::string(getenv("XDG_RUNTIME_DIR")) +
                         "/tigervnc-" + socketName + ".Xauthority";
      const char* user = getenv("WLR_XWAYLAND");
      if (user && *user) {
        setenv("TIGERVNC_XWAYLAND_REAL", user, 1);
        setenv("TIGERVNC_USER_WLR_XWAYLAND", "1", 1);
      }
      setenv("TIGERVNC_XWAYLAND_AUTH", auth.c_str(), 1);
      setenv("WLR_XWAYLAND", self, 1);
      vlog.info(_("Xwayland authority file: %s"), auth.c_str());
    } else {
      vlog.error(_("Cannot find our own executable, Xwayland runs "
                   "without an X authority file"));
    }
  }

  std::list<network::SocketListener*> listeners;
  pid_t sessionPid = -1;
  int ret = 0;

  try {
    int nestedMode = WVNC_NESTED_AUTO;
    if (nestedCompositor == "On")
      nestedMode = WVNC_NESTED_ON;
    else if (nestedCompositor == "Off")
      nestedMode = WVNC_NESTED_OFF;
    WaylandServerDesktop desktop(width, height, socketName.c_str(),
                                 xwaylandEnabled, nestedMode, nativePF);
    if (!desktop.valid()) {
      vlog.error(_("Unable to create the Wayland display"));
      return 1;
    }

    vlog.info(_("Wayland display %s created in %s (%dx%d)"),
              desktop.socketName(), getenv("XDG_RUNTIME_DIR"),
              width, height);

    rfb::VNCServerST server(desktopName, &desktop);

    bool inetd = false;
    if (inetdSock != -1) {
      inetd = true;
      if (network::isSocketListening(inetdSock)) {
        listeners.push_back(new network::TcpListener(inetdSock));
        vlog.info(_("Listening for VNC connections on inetd socket"));
      } else {
        network::Socket* sock = new network::TcpSocket(inetdSock);
        server.addSocket(sock);
      }
    }

    if (!inetd && ((const char*)rfbunixpath)[0] != '\0') {
      listeners.push_back(new network::UnixListener(rfbunixpath,
                                                    rfbunixmode));
      vlog.info(_("Listening for VNC connections on %s (mode %04o)"),
                (const char*)rfbunixpath, (int)rfbunixmode);
    }

    if (!inetd && rfbport != -1) {
      std::list<network::SocketListener*> tcp_listeners;
      const char* addr = interface;
      int port = rfbport;
      if (port == 0)
        port = 5900 + displayNum;
      if (strcasecmp(addr, "all") == 0)
        addr = nullptr;
      if (localhostOnly)
        network::createLocalTcpListeners(&tcp_listeners, port);
      else
        network::createTcpListeners(&tcp_listeners, addr, port);

      if (!tcp_listeners.empty()) {
        listeners.splice(listeners.end(), tcp_listeners);
        if (localhostOnly)
          vlog.info(_("Listening for VNC connections on local "
                      "interfaces, port %d"), port);
        else
          vlog.info(_("Listening for VNC connections on interface %s, "
                      "port %d"), (const char*)interface, port);
      }
    }

    if (!inetd && listeners.empty())
      throw std::runtime_error(_("No path or port configured for "
                                 "incoming connections"));

    // Children (session, and anything started from it) talk to us
    setenv("WAYLAND_DISPLAY", desktop.socketName(), 1);

    // vncconfig's way in (instead of the VNC X extension)
    std::unique_ptr<ControlSocket> control;
    try {
      // Not "wayland-*", which clients scan for compositor sockets
      control.reset(new ControlSocket(std::string(getenv("XDG_RUNTIME_DIR")) +
                                      "/tigervnc-" + desktop.socketName() +
                                      ".vncconfig", &server, noClipboard));
      vlog.info(_("vncconfig control socket: %s"),
                control->getPath().c_str());
      // vncconfig finds it through this, also from inside a nested
      // compositor whose WAYLAND_DISPLAY is a different socket
      setenv("TIGERVNC_VNCCONFIG", control->getPath().c_str(), 1);
      desktop.setControlSocket(control.get());
      control->onApprove = [&desktop](uint32_t id, bool accept) {
        // Same message as Xvnc's vncApproveConnection()
        desktop.approveConnection(id, accept,
                                  _("Connection rejected by local user"));
      };
    } catch (std::exception& e) {
      vlog.error(_("No vncconfig control socket: %s"), e.what());
    }

    bool sessionPending = !sessionCmd.empty();
    struct timespec startTime;
    clock_gettime(CLOCK_MONOTONIC, &startTime);

    while (!caughtTerm) {
      std::vector<struct pollfd> fds;
      std::list<network::Socket*> sockets;
      int timeout;

      // Start the session once Xwayland is up (or has had its chance)
      if (sessionPending) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        bool waited = now.tv_sec - startTime.tv_sec >= 15;
        if (!xwaylandEnabled || desktop.xwaylandReady() || waited) {
          if (xwaylandEnabled && !desktop.xwaylandReady())
            vlog.error(_("Xwayland did not start in time, starting the "
                         "session without DISPLAY"));
          sessionPid = startSession(sessionCmd, desktop.socketName(),
                                    desktop.xwaylandReady() ?
                                    desktop.xwaylandDisplay() : nullptr);
          if (sessionPid < 0) {
            ret = 1;
            break;
          }
          vlog.info(_("Started session '%s' (pid %d)"), sessionCmd[0],
                    (int)sessionPid);
          sessionPending = false;
        }
      }

      if (caughtChild) {
        int status;
        pid_t pid;
        caughtChild = 0;
        while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
          if (pid == sessionPid) {
            int sessionStatus;
            if (WIFEXITED(status)) {
              sessionStatus = WEXITSTATUS(status);
              vlog.info(_("Session exited with status %d"), sessionStatus);
            } else {
              int sig = WTERMSIG(status);
              sessionStatus = 128 + sig;
              vlog.info(_("Session terminated by signal %d"), sig);
            }
            sessionPid = -1;
            if (exitWithSession) {
              kill(-pid, SIGHUP);
              ret = sessionStatus;
              caughtTerm = 1;
            } else {
              vlog.info(_("The display keeps running until the server "
                          "is stopped (ExitWithSession is off)"));
            }
          }
        }
        if (caughtTerm)
          break;
      }

      fds.push_back({ desktop.eventFd(), POLLIN, 0 });
      fds.push_back({ signalPipe[0], POLLIN, 0 });
      fds.push_back({ control ? control->getFd() : -1, POLLIN, 0 });
      size_t watchFirst = fds.size();
      if (control)
        control->addWatcherFds(&fds);
      size_t watchCount = fds.size() - watchFirst;
      for (network::SocketListener* listener : listeners)
        fds.push_back({ listener->getFd(), POLLIN, 0 });

      server.getSockets(&sockets);
      for (auto i = sockets.begin(); i != sockets.end(); ) {
        network::Socket* sock = *i;
        if (sock->isShutdown()) {
          int fd = sock->getFd();
          server.removeSocket(sock);
          delete sock;
          i = sockets.erase(i);
          if (fd == inetdSock) {
            vlog.info(_("inetd client gone. Terminating..."));
            caughtTerm = 1;
          }
          continue;
        }
        short events = POLLIN;
        if (sock->outStream().hasBufferedData())
          events |= POLLOUT;
        fds.push_back({ sock->getFd(), events, 0 });
        ++i;
      }
      if (caughtTerm)
        break;

      timeout = core::Timer::checkTimeouts();
      if (sessionPending && (timeout < 0 || timeout > 100))
        timeout = 100;

      desktop.flush();

      int n = poll(fds.data(), fds.size(), timeout);
      if (n < 0) {
        if (errno == EINTR)
          continue;
        throw core::socket_error("poll", errno);
      }

      if (fds[1].revents & POLLIN) {
        char buf[64];
        while (read(signalPipe[0], buf, sizeof(buf)) > 0)
          ;
      }

      // Wayland clients, Xwayland, frame timers, clipboard pipes
      desktop.dispatch();

      if (control && watchCount)
        control->processWatchers(&fds[watchFirst], watchCount);
      if (control && (fds[2].revents & POLLIN))
        control->accept();

      size_t idx = watchFirst + watchCount;
      for (network::SocketListener* listener : listeners) {
        if (fds[idx++].revents & POLLIN) {
          network::Socket* sock = listener->accept();
          if (sock) {
            server.addSocket(sock);
          } else {
            vlog.info(_("Client connection rejected"));
          }
        }
      }

      core::Timer::checkTimeouts();

      for (network::Socket* sock : sockets) {
        short revents = 0;
        for (size_t j = idx; j < fds.size(); j++) {
          if (fds[j].fd == sock->getFd()) {
            revents = fds[j].revents;
            break;
          }
        }
        if (revents & (POLLIN | POLLHUP | POLLERR))
          server.processSocketReadEvent(sock);
        if (revents & POLLOUT)
          server.processSocketWriteEvent(sock);
      }

      desktop.flush();
    }

    if (caughtTerm)
      vlog.info(_("Terminating"));

    server.closeClients(_("The server is shutting down"));
  } catch (std::exception& e) {
    vlog.error("%s", e.what());
    ret = 1;
  }

  if (sessionPid > 0)
    kill(-sessionPid, SIGHUP);

  // Run listener destructors; remove UNIX sockets etc
  for (network::SocketListener* listener : listeners)
    delete listener;

  vlog.info(_("Terminated"));
  return ret;
}
