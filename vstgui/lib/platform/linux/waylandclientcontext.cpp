// This file is part of VSTGUI. It is subject to the license terms
// in the LICENSE file found in the top-level directory of this
// distribution and at http://github.com/steinbergmedia/vstgui/LICENSE

#include "waylandclientcontext.h"
#include "../../cdropsource.h"
#include "../../tasks.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <glib-unix.h>
#include <iterator>
#include <limits.h>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <string>
#include <string_view>
#include <vector>
#include <algorithm>
#include <unordered_map>

// Wayland globals
#include "wayland-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-v1-server-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"

using namespace WaylandServerDelegate;

namespace VSTGUI::Wayland  {

//------------------------------------------------------------------------
using ContextListeners = std::vector<IContextListener*>;
using NamedWaylandOutput = std::pair<uint32_t, WaylandOutput>;
using WaylandOutputs = std::vector<NamedWaylandOutput>;
using StringType = std::string;

//------------------------------------------------------------------------
// WaylandGlobals
// https://wayland.freedesktop.org/docs/html/
// https://wayland-book.com/introduction.html
//------------------------------------------------------------------------
struct WaylandGlobals
{
	using WlInterfaceName = std::string;
	using Globals = std::unordered_map<uint32_t, WlInterfaceName>;

	wl_compositor* compositor {nullptr};
	wl_seat* seat {nullptr};
	wl_data_device_manager* dataDeviceManager {nullptr};
	wl_shm* shm {nullptr};
	wl_subcompositor* subcompositor {nullptr};
	xdg_wm_base* wm_base {nullptr};
	zwp_linux_dmabuf_v1* dmabuf {nullptr};

	Globals objects; // Hold a map of all globals' interface names for better tracking!
};

//------------------------------------------------------------------------
static void handlePing (void* data, struct xdg_wm_base* xdg_wm_base, uint32_t serial)
{
	auto globals = reinterpret_cast<WaylandGlobals*> (data);
	xdg_wm_base_pong (globals->wm_base, serial);
}

//------------------------------------------------------------------------
static void addXdgWmBaseListener (WaylandGlobals& globals)
{
	static const struct xdg_wm_base_listener xdgWmBaseListener = {
	    .ping = handlePing,
	};

	xdg_wm_base_add_listener (globals.wm_base, &xdgWmBaseListener, &globals);
}

//------------------------------------------------------------------------
static void handleGlobal (void* data, struct wl_registry* registry, uint32_t name, const char* interface,
	            uint32_t version)
{
	printf ("interface: '%s', version: %d, name: %d\n", interface, version, name);

	auto& globals = *reinterpret_cast<WaylandGlobals*> (data);
	globals.objects.insert ({name, {interface}});
	if (std::string_view (interface) == wl_compositor_interface.name)
	{
		static constexpr uint32_t kVersion = 6;
		void* object =
			wl_registry_bind (registry, name, &wl_compositor_interface, std::min (kVersion, version));
		auto compositor = reinterpret_cast<wl_compositor*> (object);
		globals.compositor = compositor;
		return;
	}
	if (std::string_view (interface) == wl_subcompositor_interface.name)
	{
		static constexpr uint32_t kVersion = 1;
		void* object =
			wl_registry_bind (registry, name, &wl_subcompositor_interface, std::min (kVersion, version));
		auto subcompositor = reinterpret_cast<wl_subcompositor*> (object);
		globals.subcompositor = subcompositor;
		return;
	}
	if (std::string_view (interface) == wl_shm_interface.name)
	{
		static constexpr uint32_t kVersion = 1;
		void* object = wl_registry_bind (registry, name, &wl_shm_interface, std::min (kVersion, version));
		auto shm = reinterpret_cast<wl_shm*> (object);
		globals.shm = shm;
		return;
	}
	if (std::string_view (interface) == xdg_wm_base_interface.name)
	{
		static constexpr uint32_t kVersion = 6;
		void* object =
			wl_registry_bind (registry, name, &xdg_wm_base_interface, std::min (kVersion, version));
		auto wm_base = reinterpret_cast<xdg_wm_base*> (object);
		globals.wm_base = wm_base;
		return;
	}
	if (std::string_view (interface) == wl_data_device_manager_interface.name)
	{
		static constexpr uint32_t kVersion = 2;
		auto object = wl_registry_bind (registry, name, &wl_data_device_manager_interface,
		                                std::min (kVersion, version));
		globals.dataDeviceManager = static_cast<wl_data_device_manager*> (object);
		return;
	}
	if (std::string_view (interface) == wl_seat_interface.name)
	{
		static constexpr uint32_t kVersion = 8;
		void* object = wl_registry_bind (registry, name, &wl_seat_interface, std::min (kVersion, version));
		auto seat = reinterpret_cast<wl_seat*> (object);
		globals.seat = seat;
		return;
	}
	if (std::string_view (interface) == wl_output_interface.name)
	{
		// We bind outputs in the WaylandClientContext
		/*
		static constexpr uint32_t kVersion = 3;
		void* object =
			wl_registry_bind (registry, name, &wl_output_interface, std::min (kVersion, version));
		auto output = reinterpret_cast<wl_output*> (object);
		return;
		*/
	}
	if (std::string_view (interface) == zwp_linux_dmabuf_v1_interface.name)
	{
		static constexpr uint32_t kVersion = 4;
		void* object = wl_registry_bind (
			registry, name, &zwp_linux_dmabuf_v1_interface, std::min (kVersion, version));
		auto dmabuf = reinterpret_cast<zwp_linux_dmabuf_v1*> (object);
		globals.dmabuf = dmabuf;
		return;
	}
}

//------------------------------------------------------------------------
static void handleGlobalRemove (void* data, struct wl_registry* registry, uint32_t name)
{
	auto globals = reinterpret_cast<WaylandGlobals*> (data);
	const auto iter = globals->objects.find (name);
	if (iter == globals->objects.end ())
		return;

	globals->objects.erase (iter);
}

//------------------------------------------------------------------------
static bool bindGlobals (wl_display* display, WaylandGlobals& globals)
{
	if (!display)
		return false;

	static const struct wl_registry_listener registry_listener = {
	    .global = handleGlobal,
	    .global_remove = handleGlobalRemove,
	};

	auto registry = wl_display_get_registry (display);
	wl_registry_add_listener (registry, &registry_listener, &globals);

	// Roundtrip to call the listener's callbacks.
	wl_display_roundtrip (display);

	addXdgWmBaseListener (globals);

	return true;
}

struct ClipboardFormat
{
	const char* mime;
	IDataPackage::Type type;
};

static constexpr ClipboardFormat clipboardFormats[] = {
	{"text/uri-list", IDataPackage::kFilePath},
	{"text/plain;charset=utf-8", IDataPackage::kText},
	{"text/plain;charset=UTF-8", IDataPackage::kText},
	{"UTF8_STRING", IDataPackage::kText},
	{"text/plain", IDataPackage::kText},
	{"application/octet-stream", IDataPackage::kBinary},
};

struct ClipboardOffer
{
	explicit ClipboardOffer (wl_data_offer* offer) : offer (offer)
	{
		static const wl_data_offer_listener listener = {
			.offer = [] (void* data, wl_data_offer*, const char* mime) {
				auto self = static_cast<ClipboardOffer*> (data);
				for (size_t i = 0; i < std::size (clipboardFormats); ++i)
					if (std::string_view (mime) == clipboardFormats[i].mime)
						self->formats[i] = true;
			},
		};
		wl_data_offer_add_listener (offer, &listener, this);
	}

	~ClipboardOffer () { wl_data_offer_destroy (offer); }

	SharedPointer<IDataPackage> receive (wl_display* display, const ClipboardFormat& format,
	                                     gint64 deadline) const;

	wl_data_offer* offer;
	bool formats[std::size (clipboardFormats)] {};
};

//------------------------------------------------------------------------
// WaylandClientContext::Impl
//------------------------------------------------------------------------
struct WaylandClientContext::Impl
{
	wl_display* display = nullptr;
	WaylandGlobals globals;
	WaylandOutputs outputs;
	ContextListeners contextListeners;
	uint32_t seatCapabilities = 0;
	StringType seatName;

	wl_data_device* dataDevice {nullptr};
	wl_data_source* source {nullptr};
	std::shared_ptr<const std::string> contents;
	IDataPackage::Type sourceType {IDataPackage::kError};
	std::optional<uint32_t> serial;
	std::unique_ptr<ClipboardOffer> pending;
	std::unique_ptr<ClipboardOffer> selection;

	void initClipboard ();

	void setSeatCapabilities (int capabilities);
	void notifyListeners (IContextListener::ChangeType changeType);

	void addWaylandOutput (uint32_t name, wl_output* out);
	void removeWaylandOutput (uint32_t name);
	void addRegistryListener ();
	void addSeatListener ();
	void addOutputsListener ();
};

//------------------------------------------------------------------------
void WaylandClientContext::Impl::setSeatCapabilities (int capabilities)
{
	seatCapabilities = capabilities;
	// seatCapabilities &= ~(WL_SEAT_CAPABILITY_KEYBOARD);
	notifyListeners (IContextListener::kSeatCapabilitiesChanged);
}

//------------------------------------------------------------------------
void WaylandClientContext::Impl::notifyListeners (IContextListener::ChangeType changeType)
{
	for (auto& el : contextListeners)
		el->contextChanged (changeType);
}

//------------------------------------------------------------------------
void WaylandClientContext::Impl::addWaylandOutput (uint32_t name, wl_output* output)
{
	outputs.push_back ({name, {output}});
	notifyListeners (IContextListener::kOutputsChanged);
}

//------------------------------------------------------------------------
void WaylandClientContext::Impl::removeWaylandOutput (uint32_t name)
{
	auto iter = std::find_if (outputs.begin (), outputs.end (),
	                          [name] (const auto& el) { return el.first == name; });

	if (iter == outputs.end ())
		return;

	outputs.erase (iter);
	notifyListeners (IContextListener::kOutputsChanged);
}

//------------------------------------------------------------------------
void WaylandClientContext::Impl::addRegistryListener ()
{
	static const struct wl_registry_listener registry_listener = {
	    .global =
	        [] (void* data, struct wl_registry* registry, uint32_t name, const char* interface,
	            uint32_t version) {
		        // We only track outputs here for now
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
		        if (std::string_view (interface) == wl_output_interface.name)
		        {
			        static constexpr uint32_t kVersion = 3;
			        void* object =
			            wl_registry_bind (registry, name, &wl_output_interface, std::min (kVersion, version));
			        auto output = reinterpret_cast<wl_output*> (object);
			        self->addWaylandOutput (name, output);
			        return;
		        }

	        },
	    .global_remove =
	        [] (void* data, struct wl_registry* registry, uint32_t name) {
		        // We only track outputs here for now
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
		        self->removeWaylandOutput (name);
	        },
	};

	auto registry = wl_display_get_registry (display);
	wl_registry_add_listener (registry, &registry_listener, this);
}

//------------------------------------------------------------------------
void WaylandClientContext::Impl::addSeatListener ()
{
	static const struct wl_seat_listener listener = {
	    .capabilities =
	        [] (void* data, struct wl_seat* wl_seat, uint32_t capabilities) {
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
		        self->setSeatCapabilities (capabilities);
	        },
	    .name =
	        [] (void* data, struct wl_seat* wl_seat, const char* name) {
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
		        if (name)
			        self->seatName = name;
	        }};

	wl_seat_add_listener (globals.seat, &listener, this);
}

//------------------------------------------------------------------------
void WaylandClientContext::Impl::addOutputsListener ()
{
	static const wl_output_listener listener = {
	    .geometry =
	        [] (void* data, wl_output* wl_output, int32_t x, int32_t y, int32_t physical_width,
	            int32_t physical_height, int32_t subpixel, const char* make, const char* model,
	            int32_t transform) {
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
		        auto iter = std::find_if (
		            self->outputs.begin (), self->outputs.end (),
		            [wl_output] (const auto& el) { return el.second.handle == wl_output; });

		        if (iter != self->outputs.end ())
		        {
			        WaylandOutput& output = iter->second;
			        output.handle = wl_output;
			        output.x = x;
			        output.y = y;
			        output.physicalWidth = physical_width;
			        output.physicalHeight = physical_height;
			        output.subPixelOrientation = subpixel;
			        output.transformType = transform;
			        const std::string_view makeStr {make, sizeof (output.manufacturer)};
			        std::copy (makeStr.begin (), makeStr.end (), output.manufacturer);
			        const std::string_view modelStr {model, sizeof (output.model)};
			        std::copy (modelStr.begin (), modelStr.end (), output.model);
		        }
	        },

	    .mode =
	        [] (void* data, wl_output* wl_output, uint32_t flags, int32_t width, int32_t height,
	            int32_t refresh) {
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
		        auto iter = std::find_if (
		            self->outputs.begin (), self->outputs.end (),
		            [wl_output] (const auto& el) { return el.second.handle == wl_output; });

		        if (iter != self->outputs.end ())
		        {
			        auto& output = iter->second;
			        output.width = width;
			        output.height = height;
			        output.refreshRate = refresh;
		        }
	        },

	    .done =
	        [] (void* data, wl_output* wl_output) {
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
		        self->notifyListeners (
		            IContextListener::kOutputsChanged);
	        },

	    .scale =
	        [] (void* data, wl_output* wl_output, int32_t factor) {
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
		        auto iter = std::find_if (
		            self->outputs.begin (), self->outputs.end (),
		            [wl_output] (const auto& el) { return el.second.handle == wl_output; });

		        if (iter != self->outputs.end ())
		        {
			        auto& output = iter->second;
			        output.scaleFactor = factor;
		        }
	        },

	    .name =
	        [] (void* data, wl_output* wl_output, const char* name) {
		        // Hmm, was never called.
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
	        },

	    .description =
	        [] (void* data, wl_output* wl_output, const char* description) {
		        // Hmm, was never called.
		        auto self = reinterpret_cast<WaylandClientContext::Impl*> (data);
	        },
	};

	for (auto& output : outputs)
		wl_output_add_listener (output.second.handle, &listener, this);
}

void WaylandClientContext::Impl::initClipboard ()
{
	if (!globals.dataDeviceManager || !globals.seat)
		return;

	static const wl_data_device_listener listener = {
		.data_offer = [] (void* data, wl_data_device*, wl_data_offer* offer) {
			static_cast<Impl*> (data)->pending = std::make_unique<ClipboardOffer> (offer);
		},
		.enter = [] (void* data, wl_data_device*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t,
		             wl_data_offer*) { static_cast<Impl*> (data)->pending.reset (); },
		.leave = [] (void*, wl_data_device*) {},
		.motion = [] (void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {},
		.drop = [] (void*, wl_data_device*) {},
		.selection = [] (void* data, wl_data_device*, wl_data_offer* offer) {
			auto self = static_cast<Impl*> (data);
			self->selection = offer ? std::move (self->pending) : nullptr;
		},
	};
	dataDevice = wl_data_device_manager_get_data_device (globals.dataDeviceManager, globals.seat);
	if (dataDevice)
		wl_data_device_add_listener (dataDevice, &listener, this);
}

void WaylandClientContext::closeWayland ()
{
	if (impl->source)
		wl_data_source_destroy (impl->source);
	if (impl->dataDevice)
	{
		if (wl_data_device_get_version (impl->dataDevice) >= WL_DATA_DEVICE_RELEASE_SINCE_VERSION)
			wl_data_device_release (impl->dataDevice);
		else
			wl_data_device_destroy (impl->dataDevice);
	}
	if (impl->globals.dataDeviceManager)
		wl_data_device_manager_destroy (impl->globals.dataDeviceManager);
	impl = std::make_unique<Impl> ();
}

void WaylandClientContext::setInputSerial (uint32_t serial) { impl->serial = serial; }

static bool waitForTransfer (int fd, short events, gint64 deadline)
{
	pollfd pfd {fd, events, 0};
	for (;;)
	{
		auto remaining = deadline - g_get_monotonic_time ();
		if (remaining <= 0)
			return false;
		auto result = poll (&pfd, 1, static_cast<int> ((remaining + 999) / 1000));
		if (result >= 0 || errno != EINTR)
			return result > 0 && (pfd.revents & (events | POLLHUP));
	}
}

static void sendData (int fd, const std::string& bytes)
{
	sigset_t mask, old, pending;
	sigemptyset (&mask);
	sigaddset (&mask, SIGPIPE);
	if (pthread_sigmask (SIG_BLOCK, &mask, &old) != 0)
		return;
	sigpending (&pending);

	auto deadline = g_get_monotonic_time () + G_TIME_SPAN_SECOND;
	size_t offset = 0;
	while (offset < bytes.size ())
	{
		auto n = write (fd, bytes.data () + offset, bytes.size () - offset);
		if (n > 0)
			offset += n;
		else if (n < 0 && errno == EINTR)
			continue;
		else if (n < 0 && errno == EAGAIN && waitForTransfer (fd, POLLOUT, deadline))
			continue;
		else
		{
			if (n < 0 && errno == EPIPE && !sigismember (&pending, SIGPIPE))
			{
				timespec timeout {};
				while (sigtimedwait (&mask, nullptr, &timeout) < 0 && errno == EINTR) {}
			}
			break;
		}
	}
	pthread_sigmask (SIG_SETMASK, &old, nullptr);
}

bool WaylandClientContext::setClipboard (const SharedPointer<IDataPackage>& data)
{
	if (!impl->dataDevice || !impl->serial)
		return false;

	static const wl_data_source_listener listener = {
		.target = [] (void*, wl_data_source*, const char*) {},
		.send = [] (void* data, wl_data_source*, const char*, int fd) {
			auto bytes = static_cast<Impl*> (data)->contents;
			auto send = [fd, bytes] {
				if (g_unix_set_fd_nonblocking (fd, true, nullptr))
					sendData (fd, *bytes);
				close (fd);
			};
			pollfd pfd {fd, POLLOUT, 0};
			if (bytes->size () <= PIPE_BUF && poll (&pfd, 1, 0) > 0)
				send ();
			else
				Tasks::schedule (Tasks::backgroundQueue (), std::move (send));
		},
		.cancelled = [] (void* data, wl_data_source* source) {
			auto self = static_cast<Impl*> (data);
			wl_data_source_destroy (source);
			self->source = nullptr;
			self->contents.reset ();
		},
	};

	wl_data_source* source = nullptr;
	if (data)
	{
		if (!data->getCount ())
			return false;
		auto type = data->getDataType (0);
		auto bytes = std::make_shared<std::string> ();
		for (auto item : data.get ())
		{
			if (!item.data || item.type != type)
				return false;
			auto ptr = static_cast<const char*> (item.data);
			if (type == IDataPackage::kFilePath)
			{
				std::string path (ptr, item.dataSize);
				auto uri = g_filename_to_uri (path.c_str (), nullptr, nullptr);
				if (!uri)
					return false;
				bytes->append (uri).append ("\r\n");
				g_free (uri);
			}
			else if (type == IDataPackage::kText || type == IDataPackage::kBinary)
			{
				bytes->assign (ptr, item.dataSize);
				break;
			}
		}
		if (bytes->empty ())
			return false;
		source = wl_data_device_manager_create_data_source (impl->globals.dataDeviceManager);
		if (!source)
			return false;
		wl_data_source_add_listener (source, &listener, impl.get ());
		for (const auto& format : clipboardFormats)
			if (format.type == type)
				wl_data_source_offer (source, format.mime);
		impl->contents = std::move (bytes);
		impl->sourceType = type;
	}
	else
		impl->contents.reset ();

	wl_data_device_set_selection (impl->dataDevice, source, *impl->serial);
	if (impl->source)
		wl_data_source_destroy (impl->source);
	impl->selection.reset ();
	impl->source = source;
	wl_display_flush (impl->display);
	return true;
}

static SharedPointer<IDataPackage> makePackage (const std::string& bytes, IDataPackage::Type type)
{
	if (type == IDataPackage::kFilePath)
	{
		auto files = makeOwned<CDropSource> ();
		auto uris = g_uri_list_extract_uris (bytes.c_str ());
		for (auto uri = uris; *uri; ++uri)
		{
			char* host = nullptr;
			auto file = g_filename_from_uri (*uri, &host, nullptr);
			if (file && (!host || !g_ascii_strcasecmp (host, "localhost")))
				files->add (file, static_cast<uint32_t> (strlen (file)), type);
			g_free (file);
			g_free (host);
		}
		g_strfreev (uris);
		if (!files->getCount ())
			return nullptr;
		return files;
	}
	auto size = static_cast<uint32_t> (bytes.size ());
	if (type == IDataPackage::kText)
	{
		if (size && !bytes.back ())
			--size;
		if (!g_utf8_validate (bytes.data (), size, nullptr))
			return nullptr;
	}
	return size ? CDropSource::create (bytes.data (), size, type) : nullptr;
}

SharedPointer<IDataPackage> ClipboardOffer::receive (wl_display* display,
                                                     const ClipboardFormat& format,
                                                     gint64 deadline) const
{
	int fds[2];
	if (pipe2 (fds, O_CLOEXEC) < 0)
		return nullptr;
	wl_data_offer_receive (offer, format.mime, fds[1]);
	close (fds[1]);
	wl_display_flush (display);

	std::string bytes;
	SharedPointer<IDataPackage> result;
	while (waitForTransfer (fds[0], POLLIN, deadline))
	{
		char buffer[8192];
		auto n = read (fds[0], buffer, sizeof (buffer));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
		{
			if (n == 0)
				result = makePackage (bytes, format.type);
			break;
		}
		if (bytes.size () + n > 16 * 1024 * 1024)
			break;
		bytes.append (buffer, n);
	}
	close (fds[0]);
	return result;
}

SharedPointer<IDataPackage> WaylandClientContext::getClipboard () const
{
	if (impl->contents)
		return makePackage (*impl->contents, impl->sourceType);
	if (!impl->selection)
		return nullptr;

	auto deadline = g_get_monotonic_time () + G_TIME_SPAN_SECOND;
	auto& selection = *impl->selection;
	for (size_t i = 0; i < std::size (clipboardFormats); ++i)
	{
		if (!selection.formats[i])
			continue;
		if (auto data = selection.receive (impl->display, clipboardFormats[i], deadline))
			return data;
		if (g_get_monotonic_time () >= deadline)
			break;
	}
	return nullptr;
}

//------------------------------------------------------------------------
// WaylandClientContext
//------------------------------------------------------------------------
WaylandClientContext::WaylandClientContext ()
{
	impl = std::make_unique<Impl> ();
}

//------------------------------------------------------------------------
WaylandClientContext::~WaylandClientContext () {}
//------------------------------------------------------------------------
bool WaylandClientContext::initWayland (wl_display* display)
{
	impl->display = display;
	bool done = bindGlobals (display, impl->globals);

	impl->addRegistryListener ();
	impl->addSeatListener ();
	impl->initClipboard ();

	// Initializes seat capabilities, outputs etc.
	wl_display_roundtrip (impl->display);

	impl->addOutputsListener ();
	return done;
}

//------------------------------------------------------------------------
bool WaylandClientContext::addListener (IContextListener* listener)
{
	if (!listener)
		return false;

	impl->contextListeners.push_back (listener);
	return true;
}

//------------------------------------------------------------------------
bool WaylandClientContext::removeListener (IContextListener* listener)
{
	const auto found = [listener] (const auto el) { return el == listener; };

	auto iter = std::find_if (impl->contextListeners.begin (), impl->contextListeners.end (), found);
	if (iter == impl->contextListeners.end ())
		return false;

	impl->contextListeners.erase (iter);
	return true;
}

//------------------------------------------------------------------------
wl_compositor* WaylandClientContext::getCompositor () const
{
	return impl->globals.compositor;
}

//------------------------------------------------------------------------
wl_subcompositor* WaylandClientContext::getSubCompositor () const
{
	return impl->globals.subcompositor;
}

//------------------------------------------------------------------------
wl_shm* WaylandClientContext::getSharedMemory () const
{
	return impl->globals.shm;
}

//------------------------------------------------------------------------
wl_seat* WaylandClientContext::getSeat () const
{
	return impl->globals.seat;
}

//------------------------------------------------------------------------
xdg_wm_base* WaylandClientContext::getWindowManager () const
{
	return impl->globals.wm_base;
}

//------------------------------------------------------------------------
uint32_t WaylandClientContext::getSeatCapabilities () const
{
	return impl->seatCapabilities;
}

//------------------------------------------------------------------------
const char* WaylandClientContext::getSeatName () const
{
	return impl->seatName.data ();
}

//------------------------------------------------------------------------
int WaylandClientContext::countOutputs () const
{
	return impl->outputs.size ();
}

//------------------------------------------------------------------------
zwp_linux_dmabuf_v1* WaylandClientContext::getDmaBuffer () const
{
	return impl->globals.dmabuf;
}

//------------------------------------------------------------------------
const WaylandOutput& WaylandClientContext::getOutput (int index) const
{
	if (index < impl->outputs.size ())
		return impl->outputs[index].second;

	static WaylandOutput output {};
	return output;
}

//------------------------------------------------------------------------
} // namespace VSTGUI::Wayland
