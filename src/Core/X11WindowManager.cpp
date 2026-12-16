#include "X11WindowManager.h"

#include <SDL3/SDL.h>

#if defined(__linux__)
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include <dlfcn.h>

// Xlib's Display, declared at global scope like <X11/Xlib.h> does (`typedef struct _XDisplay Display`),
// so the function-pointer types below match Xlib's exported functions exactly: calling through an
// incompatible function-pointer type is undefined behavior and fails indirect-call CFI. It must be
// outside every namespace to be the same type as Xlib's ::_XDisplay.
struct _XDisplay; // NOLINT(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp) -- Xlib's own name
// Xlib's XErrorEvent, a typedef of an unnamed struct, which takes the typedef's name for linkage: declared the same way,
// so an error handler's type matches Xlib's XErrorHandler exactly.
struct XErrorEvent;
#endif

namespace Core::X11WindowManager
{

#if defined(__linux__)

namespace
{

// Xlib's types and entry points, declared here rather than through <X11/Xlib.h>: its macros (None,
// Bool, Status, True...) would leak into this file, and the functions are looked up in the libX11
// SDL has already loaded for its X11 video driver, so TaskSmack gains no link dependency on it.
using XAtom = unsigned long;             // Atom (an XID)
using XWindowId = unsigned long;         // Window (an XID)
constexpr XAtom X_ATOM_TYPE_ATOM = 4;    // XA_ATOM
constexpr XAtom X_ATOM_TYPE_WINDOW = 33; // XA_WINDOW
constexpr int X_SUCCESS = 0;             // Success
constexpr int X_TRUE = 1;
constexpr int X_FALSE = 0;
constexpr int FORMAT_32 = 32;
// More atoms than any window manager lists (GNOME's Mutter lists about 70).
constexpr long MAX_SUPPORTED_ATOMS = 4096;

using XInternAtomFn = XAtom (*)(::_XDisplay* display, const char* name, int onlyIfExists);
using XDefaultRootWindowFn = XWindowId (*)(::_XDisplay* display);
using XRootWindowFn = XWindowId (*)(::_XDisplay* display, int screenNumber);
using XGetWindowPropertyFn = int (*)(::_XDisplay* display,
                                     XWindowId window,
                                     XAtom property,
                                     long offset,
                                     long length,
                                     int deleteProperty,
                                     XAtom requestedType,
                                     XAtom* actualType,
                                     int* actualFormat,
                                     unsigned long* itemCount,
                                     unsigned long* bytesAfter,
                                     unsigned char** data);
using XFreeFn = int (*)(void* data);
using XErrorHandlerFn = int (*)(::_XDisplay* display, ::XErrorEvent* event);
using XSetErrorHandlerFn = XErrorHandlerFn (*)(XErrorHandlerFn handler);
using XSyncFn = int (*)(::_XDisplay* display, int discard);

/// Ignores an X error: one a read of another client's window can raise (BadWindow once it is gone), which Xlib's
/// default handler would answer with exit().
int ignoreXError(::_XDisplay* /*display*/, ::XErrorEvent* /*event*/)
{
    return 0;
}

/// dlclose()s a library handle (the reference RTLD_NOLOAD added).
struct LibraryCloser
{
    void operator()(void* library) const noexcept
    {
        dlclose(library);
    }
};

/// XFree()s a buffer Xlib returned, through the XFree looked up.
struct XFreeDeleter
{
    XFreeFn xFree = nullptr;
    void operator()(unsigned char* data) const noexcept
    {
        static_cast<void>(xFree(data));
    }
};

/// ignoreXError() as the display's error handler while it lives: the requests before it flushed to the handler in
/// place, and those made under it collected before the old handler is put back, however the scope ends.
/// Flushes the requests made so far to the handler in place, then makes ignoreXError() the handler: the one it replaced.
XErrorHandlerFn ignoreXErrorsFromNow(::_XDisplay* display, XSetErrorHandlerFn setErrorHandler, XSyncFn sync) noexcept
{
    static_cast<void>(sync(display, X_FALSE));
    return setErrorHandler(&ignoreXError);
}

class IgnoredXErrors
{
  public:
    IgnoredXErrors(::_XDisplay* display, XSetErrorHandlerFn setErrorHandler, XSyncFn sync) noexcept
        : m_Display(display),
          m_SetErrorHandler(setErrorHandler),
          m_Sync(sync),
          m_Previous(ignoreXErrorsFromNow(display, setErrorHandler, sync))
    {}
    ~IgnoredXErrors()
    {
        static_cast<void>(m_Sync(m_Display, X_FALSE));
        static_cast<void>(m_SetErrorHandler(m_Previous));
    }
    IgnoredXErrors(const IgnoredXErrors&) = delete;
    IgnoredXErrors& operator=(const IgnoredXErrors&) = delete;
    IgnoredXErrors(IgnoredXErrors&&) = delete;
    IgnoredXErrors& operator=(IgnoredXErrors&&) = delete;

  private:
    ::_XDisplay* m_Display;
    XSetErrorHandlerFn m_SetErrorHandler;
    XSyncFn m_Sync;
    XErrorHandlerFn m_Previous; // after the others: initialised last
};

/// dlsym() into the already-loaded libX11, cast to `Fn`.
template<typename Fn> [[nodiscard]] Fn lookup(void* library, const char* name) noexcept
{
    // dlsym returns void* by POSIX definition
    return reinterpret_cast<Fn>(dlsym(library, name));
}

} // namespace

bool supportsEwmhMaximize(SDL_Window* window) noexcept
{
    if (window == nullptr)
    {
        return false;
    }
    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    auto* display = static_cast<::_XDisplay*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    if (display == nullptr)
    {
        return false; // Not an X11 window
    }
    // EWMH root properties are per screen: read the root of the screen this window is on, the one SDL
    // sends its maximize request to, not the display's default screen.
    const auto screenNumber = static_cast<int>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_SCREEN_NUMBER, -1));

    // RTLD_NOLOAD: only the copy SDL loaded (or was linked against); never load a second one.
    void* library = dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD);
    if (library == nullptr)
    {
        return false; // libX11 not loaded: assume no EWMH maximize
    }

    bool supported = false;
    const auto internAtom = lookup<XInternAtomFn>(library, "XInternAtom");
    const auto defaultRootWindow = lookup<XDefaultRootWindowFn>(library, "XDefaultRootWindow");
    const auto rootWindow = lookup<XRootWindowFn>(library, "XRootWindow");
    const auto getWindowProperty = lookup<XGetWindowPropertyFn>(library, "XGetWindowProperty");
    const auto xFree = lookup<XFreeFn>(library, "XFree");
    if (internAtom != nullptr && defaultRootWindow != nullptr && getWindowProperty != nullptr && xFree != nullptr)
    {
        // onlyIfExists: an atom no client ever interned can't be in anyone's _NET_SUPPORTED list.
        const XAtom netSupported = internAtom(display, "_NET_SUPPORTED", X_TRUE);
        const XAtom maximizedVert = internAtom(display, "_NET_WM_STATE_MAXIMIZED_VERT", X_TRUE);
        const XAtom maximizedHorz = internAtom(display, "_NET_WM_STATE_MAXIMIZED_HORZ", X_TRUE);
        XAtom actualType = 0;
        int actualFormat = 0;
        unsigned long itemCount = 0;
        unsigned long bytesAfter = 0;
        unsigned char* data = nullptr;
        const XWindowId root =
            (screenNumber >= 0 && rootWindow != nullptr) ? rootWindow(display, screenNumber) : defaultRootWindow(display);
        if (netSupported != 0 &&
            getWindowProperty(display,
                              root,
                              netSupported,
                              0,
                              MAX_SUPPORTED_ATOMS,
                              X_FALSE,
                              X_ATOM_TYPE_ATOM,
                              &actualType,
                              &actualFormat,
                              &itemCount,
                              &bytesAfter,
                              &data) == X_SUCCESS &&
            data != nullptr)
        {
            if (actualType == X_ATOM_TYPE_ATOM && actualFormat == FORMAT_32)
            {
                // Xlib returns 32-bit-format items as an array of C longs (here atoms, unsigned long).
                // Xlib's documented format-32 layout
                const std::span<const unsigned long> atoms(reinterpret_cast<const unsigned long*>(data), itemCount);
                supported = supportedListHasMaximize(atoms, maximizedVert, maximizedHorz);
            }
            xFree(data);
        }
    }
    dlclose(library); // Drops only the reference RTLD_NOLOAD added
    return supported;
}

std::optional<std::string> windowManagerName(SDL_Window* window)
{
    if (window == nullptr)
    {
        return std::nullopt;
    }
    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    auto* display = static_cast<::_XDisplay*>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
    if (display == nullptr)
    {
        return std::nullopt; // Not an X11 window
    }
    const auto screenNumber = static_cast<int>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_SCREEN_NUMBER, -1));
    // RTLD_NOLOAD's reference, dropped however this returns.
    const std::unique_ptr<void, LibraryCloser> library(dlopen("libX11.so.6", RTLD_LAZY | RTLD_NOLOAD));
    if (library == nullptr)
    {
        return std::nullopt;
    }
    const auto internAtom = lookup<XInternAtomFn>(library.get(), "XInternAtom");
    const auto defaultRootWindow = lookup<XDefaultRootWindowFn>(library.get(), "XDefaultRootWindow");
    const auto rootWindow = lookup<XRootWindowFn>(library.get(), "XRootWindow");
    const auto getWindowProperty = lookup<XGetWindowPropertyFn>(library.get(), "XGetWindowProperty");
    const auto xFree = lookup<XFreeFn>(library.get(), "XFree");
    const auto setErrorHandler = lookup<XSetErrorHandlerFn>(library.get(), "XSetErrorHandler");
    const auto sync = lookup<XSyncFn>(library.get(), "XSync");
    if (internAtom == nullptr || defaultRootWindow == nullptr || getWindowProperty == nullptr || xFree == nullptr ||
        setErrorHandler == nullptr || sync == nullptr)
    {
        return std::nullopt;
    }
    // onlyIfExists: an atom no client ever interned can't name a property anyone set.
    const XAtom supportingCheck = internAtom(display, "_NET_SUPPORTING_WM_CHECK", X_TRUE);
    const XAtom wmName = internAtom(display, "_NET_WM_NAME", X_TRUE);
    const XAtom utf8String = internAtom(display, "UTF8_STRING", X_TRUE);
    if (supportingCheck == 0 || wmName == 0 || utf8String == 0)
    {
        return std::nullopt;
    }
    const XWindowId root = (screenNumber >= 0 && rootWindow != nullptr) ? rootWindow(display, screenNumber) : defaultRootWindow(display);

    // The window the root names belongs to another client, the window manager, and may be gone (one that exited or was
    // replaced can leave a stale id): a read of it raises BadWindow, which Xlib's default handler answers with exit().
    // So the reads run under a handler that ignores errors, put back however this returns. Process-wide while it runs:
    // the main thread only, as SDL's X11 calls are.
    const IgnoredXErrors ignored(display, setErrorHandler, sync);

    // One property of @p owner: its items' bytes when it has the type and format asked for, else nothing.
    const auto readProperty = [&](XWindowId owner, XAtom property, XAtom type, int format) -> std::optional<std::string>
    {
        XAtom actualType = 0;
        int actualFormat = 0;
        unsigned long itemCount = 0;
        unsigned long bytesAfter = 0;
        unsigned char* data = nullptr;
        constexpr long MAX_LONGS = 256; // a window id, or a name of up to 1 KiB
        const int status = getWindowProperty(
            display, owner, property, 0, MAX_LONGS, X_FALSE, type, &actualType, &actualFormat, &itemCount, &bytesAfter, &data);
        const std::unique_ptr<unsigned char, XFreeDeleter> held(data, XFreeDeleter{xFree}); // freed however this returns
        if (status != X_SUCCESS || held == nullptr || actualType != type || actualFormat != format)
        {
            return std::nullopt;
        }
        // Xlib returns 32-bit-format items as C longs, 8-bit ones as bytes.
        const std::size_t size = format == FORMAT_32 ? itemCount * sizeof(unsigned long) : itemCount;
        return std::string(reinterpret_cast<const char*>(held.get()), size); // Xlib's documented layout
    };
    const auto checkWindowOf = [&](XWindowId owner) -> XWindowId
    {
        const std::optional<std::string> check = readProperty(owner, supportingCheck, X_ATOM_TYPE_WINDOW, FORMAT_32);
        XWindowId id = 0;
        if (check.has_value() && check->size() == sizeof(id))
        {
            std::memcpy(&id, check->data(), sizeof(id));
        }
        return id;
    };
    return nameFromCheckWindow(root, checkWindowOf, [&](XWindowId owner) { return readProperty(owner, wmName, utf8String, 8); });
}

#else

bool supportsEwmhMaximize(SDL_Window* /*window*/) noexcept
{
    return false;
}

std::optional<std::string> windowManagerName(SDL_Window* /*window*/)
{
    return std::nullopt;
}

#endif

} // namespace Core::X11WindowManager
