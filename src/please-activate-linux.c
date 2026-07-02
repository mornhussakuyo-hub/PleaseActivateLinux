#define _POSIX_C_SOURCE 200809L

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>
#include <X11/extensions/Xrender.h>
#include <cairo/cairo-xlib.h>
#include <errno.h>
#include <fcntl.h>
#include <pango/pangocairo.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define MAX_MONITORS 32
#define WATERMARK_MARGIN 28
#define SOCKET_NAME "please-activate-linux.sock"
#define STATE_DIR_NAME "please-activate-linux"
#define STATE_FILE_NAME "state"

typedef struct {
    int x;
    int y;
    int width;
    int height;
} Monitor;

typedef struct {
    Window win;
    int width;
    int height;
} Overlay;

typedef struct {
    Display *display;
    int screen;
    Window root;
    Visual *visual;
    int depth;
    Colormap colormap;
    int xrandr_event_base;
    int xrandr_error_base;
    bool has_xrandr;
    bool visible;
    bool running;
    int server_fd;
    Overlay overlays[MAX_MONITORS];
    int overlay_count;
    char distro[256];
    char line1[512];
    char line2[512];
    int line1_height;
    int line2_height;
    int text_width;
    int text_height;
    time_t last_raise;
} App;

static volatile sig_atomic_t stop_requested = 0;

static void on_signal(int signum) {
    (void)signum;
    stop_requested = 1;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void trim_newline(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
}

static void trim_spaces(char *s) {
    char *start = s;
    while (*start == ' ' || *start == '\t') {
        start++;
    }
    if (start != s) {
        memmove(s, start, strlen(start) + 1);
    }

    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static void unquote_value(char *s) {
    trim_spaces(s);
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        memmove(s, s + 1, len - 2);
        s[len - 2] = '\0';
    }
}

static bool contains_case_insensitive(const char *haystack, const char *needle) {
    if (!*needle) {
        return true;
    }

    size_t needle_len = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, needle_len) == 0) {
            return true;
        }
    }
    return false;
}

static void read_os_release_value(const char *key, char *out, size_t out_size) {
    FILE *file = fopen("/etc/os-release", "r");
    if (!file) {
        return;
    }

    char line[512];
    size_t key_len = strlen(key);
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, key, key_len) == 0 && line[key_len] == '=') {
            snprintf(out, out_size, "%s", line + key_len + 1);
            trim_newline(out);
            unquote_value(out);
            break;
        }
    }

    fclose(file);
}

static void load_distro_name(char *out, size_t out_size) {
    char name[256] = {0};
    char pretty[256] = {0};

    read_os_release_value("NAME", name, sizeof(name));
    read_os_release_value("PRETTY_NAME", pretty, sizeof(pretty));

    const char *source = name[0] ? name : pretty;
    if (!source[0]) {
        source = "Linux";
    }

    if (contains_case_insensitive(source, "linux")) {
        snprintf(out, out_size, "%s", source);
    } else {
        snprintf(out, out_size, "%s Linux", source);
    }
}

static void refresh_text(App *app) {
    load_distro_name(app->distro, sizeof(app->distro));
    snprintf(app->line1, sizeof(app->line1), "激活 %s", app->distro);
    snprintf(app->line2, sizeof(app->line2), "转到“设置”以激活%s", app->distro);
}

static bool make_dir_recursive(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) < 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }

    return mkdir(tmp, 0700) == 0 || errno == EEXIST;
}

static void socket_path(char *out, size_t out_size) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime && runtime[0]) {
        snprintf(out, out_size, "%s/%s", runtime, SOCKET_NAME);
        return;
    }

    snprintf(out, out_size, "/tmp/%s.%ld", SOCKET_NAME, (long)getuid());
}

static void state_dir(char *out, size_t out_size) {
    const char *state_home = getenv("XDG_STATE_HOME");
    if (state_home && state_home[0]) {
        snprintf(out, out_size, "%s/%s", state_home, STATE_DIR_NAME);
        return;
    }

    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(out, out_size, "%s/.local/state/%s", home, STATE_DIR_NAME);
        return;
    }

    snprintf(out, out_size, "/tmp/%s.%ld", STATE_DIR_NAME, (long)getuid());
}

static void state_path(char *out, size_t out_size) {
    char dir[PATH_MAX];
    state_dir(dir, sizeof(dir));

    size_t dir_len = strlen(dir);
    size_t file_len = strlen(STATE_FILE_NAME);
    if (dir_len + 1 + file_len + 1 > out_size) {
        out[0] = '\0';
        return;
    }

    memcpy(out, dir, dir_len);
    out[dir_len] = '/';
    memcpy(out + dir_len + 1, STATE_FILE_NAME, file_len + 1);
}

static bool read_visible_state(void) {
    char path[PATH_MAX];
    state_path(path, sizeof(path));
    if (!path[0]) {
        return true;
    }

    FILE *file = fopen(path, "r");
    if (!file) {
        return true;
    }

    char state[64] = {0};
    if (!fgets(state, sizeof(state), file)) {
        fclose(file);
        return true;
    }
    fclose(file);

    trim_newline(state);
    return strcmp(state, "hidden") != 0;
}

static bool write_visible_state(bool visible) {
    char dir[PATH_MAX];
    char path[PATH_MAX];
    state_dir(dir, sizeof(dir));
    state_path(path, sizeof(path));
    if (!path[0]) {
        return false;
    }

    if (!make_dir_recursive(dir)) {
        return false;
    }

    FILE *file = fopen(path, "w");
    if (!file) {
        return false;
    }

    fprintf(file, "%s\n", visible ? "visible" : "hidden");
    fclose(file);
    return true;
}

static void warn_if_state_not_saved(bool saved) {
    if (!saved) {
        fprintf(stderr, "warning: failed to persist visibility state\n");
    }
}

static bool find_argb_visual(App *app) {
    XVisualInfo template = {0};
    template.screen = app->screen;
    template.depth = 32;
    template.class = TrueColor;

    int count = 0;
    XVisualInfo *infos = XGetVisualInfo(app->display, VisualScreenMask | VisualDepthMask | VisualClassMask, &template, &count);
    if (!infos) {
        return false;
    }

    for (int i = 0; i < count; i++) {
        XRenderPictFormat *format = XRenderFindVisualFormat(app->display, infos[i].visual);
        if (format && format->type == PictTypeDirect && format->direct.alphaMask) {
            app->visual = infos[i].visual;
            app->depth = infos[i].depth;
            XFree(infos);
            return true;
        }
    }

    XFree(infos);
    return false;
}

static void measure_text(App *app) {
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t *cr = cairo_create(surface);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Segoe UI, Microsoft YaHei, Noto Sans CJK SC, Sans 15");

    int width1 = 0;
    int width2 = 0;
    pango_layout_set_font_description(layout, font);

    pango_layout_set_text(layout, app->line1, -1);
    pango_layout_get_pixel_size(layout, &width1, &app->line1_height);

    pango_layout_set_text(layout, app->line2, -1);
    pango_layout_get_pixel_size(layout, &width2, &app->line2_height);

    app->text_width = (width1 > width2 ? width1 : width2) + 2;
    app->text_height = app->line1_height + app->line2_height + 2;

    pango_font_description_free(font);
    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
}

static void draw_overlay(App *app, Overlay *overlay) {
    cairo_surface_t *surface = cairo_xlib_surface_create(app->display, overlay->win, app->visual, overlay->width, overlay->height);
    cairo_t *cr = cairo_create(surface);

    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Segoe UI, Microsoft YaHei, Noto Sans CJK SC, Sans 15");
    pango_layout_set_font_description(layout, font);

    cairo_set_source_rgba(cr, 0.58, 0.58, 0.58, 0.72);
    pango_layout_set_text(layout, app->line1, -1);
    cairo_move_to(cr, 0, 0);
    pango_cairo_show_layout(cr, layout);

    pango_layout_set_text(layout, app->line2, -1);
    cairo_move_to(cr, 0, app->line1_height);
    pango_cairo_show_layout(cr, layout);

    pango_font_description_free(font);
    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    cairo_surface_destroy(surface);
    XFlush(app->display);
}

static void set_window_atoms(App *app, Window win) {
    Atom window_type = XInternAtom(app->display, "_NET_WM_WINDOW_TYPE", False);
    Atom dock = XInternAtom(app->display, "_NET_WM_WINDOW_TYPE_DOCK", False);
    XChangeProperty(app->display, win, window_type, XA_ATOM, 32, PropModeReplace, (unsigned char *)&dock, 1);

    Atom state = XInternAtom(app->display, "_NET_WM_STATE", False);
    Atom states[] = {
        XInternAtom(app->display, "_NET_WM_STATE_ABOVE", False),
        XInternAtom(app->display, "_NET_WM_STATE_STICKY", False),
        XInternAtom(app->display, "_NET_WM_STATE_SKIP_TASKBAR", False),
        XInternAtom(app->display, "_NET_WM_STATE_SKIP_PAGER", False),
    };
    XChangeProperty(app->display, win, state, XA_ATOM, 32, PropModeReplace, (unsigned char *)states, 4);
}

static void make_click_through(App *app, Window win) {
    XserverRegion empty = XFixesCreateRegion(app->display, NULL, 0);
    XFixesSetWindowShapeRegion(app->display, win, ShapeInput, 0, 0, empty);
    XFixesDestroyRegion(app->display, empty);
}

static int get_monitors(App *app, Monitor *monitors, int max_monitors) {
    int count = 0;

    if (app->has_xrandr) {
        int rr_count = 0;
        XRRMonitorInfo *rr_monitors = XRRGetMonitors(app->display, app->root, True, &rr_count);
        if (rr_monitors) {
            for (int i = 0; i < rr_count && count < max_monitors; i++) {
                if (rr_monitors[i].width <= 0 || rr_monitors[i].height <= 0) {
                    continue;
                }
                monitors[count++] = (Monitor){
                    .x = rr_monitors[i].x,
                    .y = rr_monitors[i].y,
                    .width = rr_monitors[i].width,
                    .height = rr_monitors[i].height,
                };
            }
            XRRFreeMonitors(rr_monitors);
        }
    }

    if (count == 0) {
        monitors[count++] = (Monitor){
            .x = 0,
            .y = 0,
            .width = DisplayWidth(app->display, app->screen),
            .height = DisplayHeight(app->display, app->screen),
        };
    }

    return count;
}

static void destroy_overlays(App *app) {
    for (int i = 0; i < app->overlay_count; i++) {
        if (app->overlays[i].win) {
            XDestroyWindow(app->display, app->overlays[i].win);
            app->overlays[i].win = 0;
        }
    }
    app->overlay_count = 0;
    XFlush(app->display);
}

static void create_overlays(App *app) {
    destroy_overlays(app);

    if (!app->visible) {
        return;
    }

    Monitor monitors[MAX_MONITORS];
    int monitor_count = get_monitors(app, monitors, MAX_MONITORS);

    for (int i = 0; i < monitor_count; i++) {
        int width = app->text_width;
        int height = app->text_height;
        int x = monitors[i].x + monitors[i].width - width - WATERMARK_MARGIN;
        int y = monitors[i].y + monitors[i].height - height - WATERMARK_MARGIN;

        if (x < monitors[i].x) {
            x = monitors[i].x;
        }
        if (y < monitors[i].y) {
            y = monitors[i].y;
        }

        XSetWindowAttributes attrs = {0};
        attrs.override_redirect = True;
        attrs.colormap = app->colormap;
        attrs.background_pixel = 0;
        attrs.border_pixel = 0;
        attrs.event_mask = ExposureMask | StructureNotifyMask;

        Window win = XCreateWindow(app->display, app->root, x, y, (unsigned int)width, (unsigned int)height, 0,
                                   app->depth, InputOutput, app->visual,
                                   CWOverrideRedirect | CWColormap | CWBackPixel | CWBorderPixel | CWEventMask,
                                   &attrs);

        set_window_atoms(app, win);
        make_click_through(app, win);

        app->overlays[app->overlay_count++] = (Overlay){
            .win = win,
            .width = width,
            .height = height,
        };

        draw_overlay(app, &app->overlays[app->overlay_count - 1]);
        XMapRaised(app->display, win);
    }

    XFlush(app->display);
}

static void raise_overlays(App *app) {
    if (!app->visible) {
        return;
    }

    for (int i = 0; i < app->overlay_count; i++) {
        XRaiseWindow(app->display, app->overlays[i].win);
    }
    XFlush(app->display);
}

static int connect_to_server(void) {
    char path[PATH_MAX];
    socket_path(path, sizeof(path));

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(path);
    if (path_len >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, path, path_len + 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }

    return fd;
}

static int setup_server_socket(void) {
    char path[PATH_MAX];
    socket_path(path, sizeof(path));

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    size_t path_len = strlen(path);
    if (path_len >= sizeof(addr.sun_path)) {
        errno = ENAMETOOLONG;
        perror("socket path");
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, path, path_len + 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        if (errno == EADDRINUSE) {
            int probe = connect_to_server();
            if (probe >= 0) {
                close(probe);
                fprintf(stderr, "please-activate-linuxd is already running\n");
                close(fd);
                return -1;
            }
            unlink(path);
            if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
                perror("bind");
                close(fd);
                return -1;
            }
        } else {
            perror("bind");
            close(fd);
            return -1;
        }
    }

    chmod(path, 0600);

    if (listen(fd, 8) < 0) {
        perror("listen");
        close(fd);
        unlink(path);
        return -1;
    }

    return fd;
}

static void reply_client(int fd, const char *message) {
    ssize_t ignored = write(fd, message, strlen(message));
    (void)ignored;
}

static void recreate_with_text(App *app) {
    refresh_text(app);
    measure_text(app);
    create_overlays(app);
}

static void handle_command(App *app) {
    int client = accept(app->server_fd, NULL, NULL);
    if (client < 0) {
        return;
    }

    char command[128] = {0};
    ssize_t read_len = read(client, command, sizeof(command) - 1);
    if (read_len <= 0) {
        close(client);
        return;
    }
    command[read_len] = '\0';
    trim_newline(command);
    trim_spaces(command);

    if (strcmp(command, "show") == 0) {
        app->visible = true;
        write_visible_state(true);
        create_overlays(app);
        reply_client(client, "visible\n");
    } else if (strcmp(command, "hide") == 0) {
        app->visible = false;
        write_visible_state(false);
        destroy_overlays(app);
        reply_client(client, "hidden\n");
    } else if (strcmp(command, "toggle") == 0) {
        app->visible = !app->visible;
        write_visible_state(app->visible);
        create_overlays(app);
        reply_client(client, app->visible ? "visible\n" : "hidden\n");
    } else if (strcmp(command, "status") == 0) {
        reply_client(client, app->visible ? "visible\n" : "hidden\n");
    } else if (strcmp(command, "reload") == 0) {
        recreate_with_text(app);
        reply_client(client, "reloaded\n");
    } else if (strcmp(command, "quit") == 0) {
        app->running = false;
        reply_client(client, "stopping\n");
    } else {
        reply_client(client, "unknown command\n");
    }

    close(client);
}

static void handle_x_events(App *app) {
    while (XPending(app->display)) {
        XEvent event;
        XNextEvent(app->display, &event);

        if (app->has_xrandr && event.type == app->xrandr_event_base + RRScreenChangeNotify) {
            XRRUpdateConfiguration(&event);
            create_overlays(app);
            continue;
        }

        if (event.type == Expose) {
            for (int i = 0; i < app->overlay_count; i++) {
                if (app->overlays[i].win == event.xexpose.window) {
                    draw_overlay(app, &app->overlays[i]);
                    break;
                }
            }
        }
    }
}

static int daemon_main(void) {
    if (getenv("WAYLAND_DISPLAY") && !getenv("DISPLAY")) {
        fprintf(stderr, "PleaseActivateLinux needs an X11 session. Wayland global overlays are not supported.\n");
        return 1;
    }

    App app = {0};
    app.running = true;
    app.visible = read_visible_state();
    app.display = XOpenDisplay(NULL);
    if (!app.display) {
        fprintf(stderr, "Could not open X display. Make sure DISPLAY and XAUTHORITY are set.\n");
        return 1;
    }

    app.screen = DefaultScreen(app.display);
    app.root = RootWindow(app.display, app.screen);
    app.has_xrandr = XRRQueryExtension(app.display, &app.xrandr_event_base, &app.xrandr_error_base);
    if (app.has_xrandr) {
        XRRSelectInput(app.display, app.root, RRScreenChangeNotifyMask);
    }

    if (!find_argb_visual(&app)) {
        fprintf(stderr, "Could not find a 32-bit ARGB X11 visual for transparent overlays.\n");
        XCloseDisplay(app.display);
        return 1;
    }
    app.colormap = XCreateColormap(app.display, app.root, app.visual, AllocNone);

    app.server_fd = setup_server_socket();
    if (app.server_fd < 0) {
        XFreeColormap(app.display, app.colormap);
        XCloseDisplay(app.display);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    recreate_with_text(&app);

    while (app.running && !stop_requested) {
        int x_fd = ConnectionNumber(app.display);
        int max_fd = x_fd > app.server_fd ? x_fd : app.server_fd;
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(x_fd, &fds);
        FD_SET(app.server_fd, &fds);

        struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
        int ready = select(max_fd + 1, &fds, NULL, NULL, &timeout);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            break;
        }

        if (ready > 0 && FD_ISSET(app.server_fd, &fds)) {
            handle_command(&app);
        }

        if (ready > 0 && FD_ISSET(x_fd, &fds)) {
            handle_x_events(&app);
        }

        time_t now = time(NULL);
        if (now != app.last_raise) {
            app.last_raise = now;
            raise_overlays(&app);
        }
    }

    destroy_overlays(&app);

    char path[PATH_MAX];
    socket_path(path, sizeof(path));
    close(app.server_fd);
    unlink(path);

    XFreeColormap(app.display, app.colormap);
    XCloseDisplay(app.display);
    return 0;
}

static bool send_command(const char *command, char *reply, size_t reply_size) {
    int fd = connect_to_server();
    if (fd < 0) {
        return false;
    }

    ssize_t ignored = write(fd, command, strlen(command));
    (void)ignored;
    ignored = write(fd, "\n", 1);
    (void)ignored;

    ssize_t len = read(fd, reply, reply_size - 1);
    if (len < 0) {
        len = 0;
    }
    reply[len] = '\0';
    close(fd);
    return true;
}

static bool wait_for_server(void) {
    for (int i = 0; i < 40; i++) {
        int fd = connect_to_server();
        if (fd >= 0) {
            close(fd);
            return true;
        }
        struct timespec delay = {.tv_sec = 0, .tv_nsec = 50000000L};
        nanosleep(&delay, NULL);
    }
    return false;
}

static bool start_daemon(const char *self_path) {
    int existing = connect_to_server();
    if (existing >= 0) {
        close(existing);
        return true;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return false;
    }

    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execl(self_path, "please-activate-linuxd", "--daemon", (char *)NULL);
        _exit(127);
    }

    return wait_for_server();
}

static void usage(FILE *stream) {
    fprintf(stream,
            "Usage: acl <show|hide|toggle|status|reload|start|quit>\n"
            "       please-activate-linuxd --daemon\n");
}

static int cli_main(int argc, char **argv) {
    if (argc < 2) {
        usage(stderr);
        return 2;
    }

    char self_path[PATH_MAX];
    ssize_t self_len = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
    if (self_len < 0) {
        perror("readlink");
        return 1;
    }
    self_path[self_len] = '\0';

    const char *command = argv[1];
    char reply[256] = {0};

    if (strcmp(command, "start") == 0) {
        if (!start_daemon(self_path)) {
            fprintf(stderr, "failed to start please-activate-linuxd\n");
            return 1;
        }
        puts("running");
        return 0;
    }

    if (strcmp(command, "show") == 0) {
        warn_if_state_not_saved(write_visible_state(true));
        if (!send_command("show", reply, sizeof(reply))) {
            if (!start_daemon(self_path) || !send_command("show", reply, sizeof(reply))) {
                fprintf(stderr, "failed to show watermark\n");
                return 1;
            }
        }
        fputs(reply, stdout);
        return 0;
    }

    if (strcmp(command, "hide") == 0) {
        warn_if_state_not_saved(write_visible_state(false));
        if (send_command("hide", reply, sizeof(reply))) {
            fputs(reply, stdout);
        } else {
            puts("hidden");
        }
        return 0;
    }

    if (strcmp(command, "toggle") == 0) {
        if (send_command("toggle", reply, sizeof(reply))) {
            fputs(reply, stdout);
            return 0;
        }

        bool next_visible = !read_visible_state();
        warn_if_state_not_saved(write_visible_state(next_visible));
        if (next_visible) {
            if (!start_daemon(self_path) || !send_command("show", reply, sizeof(reply))) {
                fprintf(stderr, "failed to show watermark\n");
                return 1;
            }
            fputs(reply, stdout);
        } else {
            puts("hidden");
        }
        return 0;
    }

    if (strcmp(command, "status") == 0) {
        if (send_command("status", reply, sizeof(reply))) {
            fputs(reply, stdout);
            return 0;
        }
        printf("%s (daemon stopped)\n", read_visible_state() ? "visible" : "hidden");
        return 0;
    }

    if (strcmp(command, "reload") == 0 || strcmp(command, "quit") == 0) {
        if (!send_command(command, reply, sizeof(reply))) {
            fprintf(stderr, "please-activate-linuxd is not running\n");
            return 1;
        }
        fputs(reply, stdout);
        return 0;
    }

    usage(stderr);
    return 2;
}

int main(int argc, char **argv) {
    const char *name = base_name(argv[0]);
    if ((argc >= 2 && strcmp(argv[1], "--daemon") == 0) || strcmp(name, "please-activate-linuxd") == 0) {
        return daemon_main();
    }

    return cli_main(argc, argv);
}
