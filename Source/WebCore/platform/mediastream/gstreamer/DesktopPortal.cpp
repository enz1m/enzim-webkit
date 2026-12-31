/*
 * Copyright (C) 2025 Igalia S.L.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * aint with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"
#include "DesktopPortal.h"

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER)

#include "GRefPtrGStreamer.h"
#include "GStreamerCommon.h"
#include <gst/video/video-format.h>
#include <optional>
#include <wtf/HexNumber.h>
#include <wtf/WeakRandomNumber.h>
#include <wtf/glib/GLibExtras.h>
#include <wtf/glib/GMallocString.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/text/StringBuilder.h>

#if GST_CHECK_VERSION(1, 24, 0)
#include <gst/video/video-info-dma.h>
#endif

namespace WebCore {

// How long the portal may take to accept a call. What it answers then waits for the person, even
// where no dialog belongs to the request: a desktop can be busy with the dialog of another one.
static constexpr Seconds portalTimeout = 15_s;

static constexpr auto portalName = "org.freedesktop.portal.Desktop"_s;
static constexpr auto portalPath = "/org/freedesktop/portal/desktop"_s;

static GRefPtr<GDBusConnection> sessionBus()
{
    GUniqueOutPtr<GError> error;
    GRefPtr connection = adoptGRef(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error.outPtr()));
    if (!connection)
        SAFE_GST_PRINTERRLN("Unable to connect to the Desktop portal: %s", UTF8CStringView::unsafeFromUTF8(error->message));
    return connection;
}

String DesktopPortal::createToken()
{
    return makeString("WebKit"_s, weakRandomNumber<uint32_t>());
}

// Portals drop options they do not know, but the token reaches the desktop as part of the request's
// path. It holds only letters, digits and underscores.
static String createTokenNamingSite(const String& site)
{
    StringBuilder token;
    token.append("enzim_site_"_s);
    for (auto byte : site.utf8().span())
        token.append(hex(static_cast<unsigned char>(byte), 2, Lowercase));
    token.append('_', weakRandomNumber<uint32_t>());
    return token.toString();
}

DesktopPortal::DesktopPortal(ASCIILiteral interfaceName, GRefPtr<GDBusConnection>&& connection)
    : m_connection(WTF::move(connection))
    , m_interfaceName(interfaceName)
{
}

DesktopPortal::~DesktopPortal()
{
    stop();
}

void DesktopPortal::stop()
{
    if (GRefPtr cancellable = std::exchange(m_cancellable, nullptr))
        g_cancellable_cancel(cancellable.get());

    if (m_responseSignalId) {
        // The dialog of a request nobody waits for anymore goes away with it.
        g_dbus_connection_call(m_connection.get(), portalName.characters(), m_requestPath.utf8().legacyCStringPointer(), "org.freedesktop.portal.Request",
            "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
    }
    stopWaitingForResponse();
}

void DesktopPortal::stopWaitingForResponse()
{
    if (auto signalId = std::exchange(m_responseSignalId, 0))
        g_dbus_connection_signal_unsubscribe(m_connection.get(), signalId);
    m_responseCallback = nullptr;
}

String DesktopPortal::objectPath(ASCIILiteral kind, const String& token) const
{
    auto uniqueName = StringView::fromLatin1(g_dbus_connection_get_unique_name(m_connection.get()));
    auto sender = makeStringByReplacingAll(uniqueName.substring(1), '.', '_');
    return makeString(portalPath, '/', kind, '/', sender, '/', token);
}

void DesktopPortal::call(ASCIILiteral interfaceName, ASCIILiteral method, GVariant* parameters, ReplyCallback&& callback)
{
    struct Call {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Call);
        GRefPtr<GCancellable> cancellable;
        ASCIILiteral method;
        ReplyCallback callback;
    };

    if (!m_cancellable)
        m_cancellable = adoptGRef(g_cancellable_new());

    g_dbus_connection_call_with_unix_fd_list(m_connection.get(), portalName.characters(), portalPath.characters(), interfaceName.characters(), method.characters(),
        parameters, nullptr, G_DBUS_CALL_FLAGS_NONE, portalTimeout.millisecondsAs<int>(), nullptr, m_cancellable.get(), [](GObject* connection, GAsyncResult* result, gpointer userData) {
            std::unique_ptr<Call> call(static_cast<Call*>(userData));
            GUniqueOutPtr<GError> error;
            GRefPtr<GUnixFDList> fdList;
            GRefPtr reply = adoptGRef(g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(connection), &fdList.outPtr(), result, &error.outPtr()));
            // A cancelled call belongs to an exchange that is over, and maybe to a portal that is gone.
            if (g_cancellable_is_cancelled(call->cancellable.get()))
                return;
            if (error)
                SAFE_GST_PRINTERRLN("Desktop portal %s error: %s", call->method, UTF8CStringView::unsafeFromUTF8(error->message));
            call->callback(WTF::move(reply), WTF::move(fdList));
        }, makeUnique<Call>(Call { m_cancellable, method, WTF::move(callback) }).release());
}

void DesktopPortal::getProperty(ASCIILiteral name, Function<void(GRefPtr<GVariant>&&)>&& callback)
{
    call("org.freedesktop.DBus.Properties"_s, "Get"_s, g_variant_new("(ss)", m_interfaceName.characters(), name.characters()), [callback = WTF::move(callback)](auto&& reply, auto&&) {
        GRefPtr<GVariant> property;
        if (reply && g_variant_is_of_type(reply.get(), G_VARIANT_TYPE("(v)")))
            g_variant_get(reply.get(), "(v)", &property.outPtr());
        callback(WTF::move(property));
    });
}

void DesktopPortal::request(ASCIILiteral method, NOESCAPE const CreateParameters& createParameters, Function<void(GRefPtr<GVariant>&&)>&& callback, const String& token)
{
    m_requestPath = objectPath("request"_s, token);
    m_responseCallback = WTF::move(callback);
    // Listen before asking, so that an immediate response is not missed.
    m_responseSignalId = g_dbus_connection_signal_subscribe(m_connection.get(), portalName.characters(), "org.freedesktop.portal.Request",
        "Response", m_requestPath.utf8().legacyCStringPointer(), nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE, [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* parameters, gpointer userData) {
            Ref { *static_cast<DesktopPortal*>(userData) }->didReceiveResponse(parameters);
        }, this, nullptr);

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", gVariantNewString(token.utf8()));
    call(m_interfaceName, method, createParameters(options), [this](auto&& reply, auto&&) {
        if (!reply)
            fail();
    });
}

void DesktopPortal::didReceiveResponse(GVariant* parameters)
{
    auto callback = WTF::move(m_responseCallback);
    stopWaitingForResponse();
    if (!callback)
        return;

    if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})"))) {
        fail();
        return;
    }

    uint32_t response;
    GRefPtr<GVariant> results;
    g_variant_get(parameters, "(u@a{sv})", &response, &results.outPtr());
    if (response) {
        fail();
        return;
    }
    callback(WTF::move(results));
}

void DesktopPortal::openPipeWireRemote(GVariant* parameters, Function<void(int)>&& callback)
{
    call(m_interfaceName, "OpenPipeWireRemote"_s, parameters, [this, callback = WTF::move(callback)](auto&& reply, auto&& fdList) {
        int fd = -1;
        if (reply && fdList && g_variant_is_of_type(reply.get(), G_VARIANT_TYPE("(h)"))) {
            int index;
            g_variant_get(reply.get(), "(h)", &index);
            GUniqueOutPtr<GError> error;
            fd = g_unix_fd_list_get(fdList.get(), index, &error.outPtr());
            if (error)
                SAFE_GST_PRINTERRLN("Unable to open pipewire remote. Error: %s", UTF8CStringView::unsafeFromUTF8(error->message));
        }
        if (fd == -1) {
            fail();
            return;
        }
        callback(fd);
    });
}

RefPtr<DesktopPortalCamera> DesktopPortalCamera::create()
{
    auto connection = sessionBus();
    if (!connection)
        return nullptr;
    return adoptRef(*new DesktopPortalCamera(WTF::move(connection)));
}

DesktopPortalCamera::DesktopPortalCamera(GRefPtr<GDBusConnection>&& connection)
    : DesktopPortal("org.freedesktop.portal.Camera"_s, WTF::move(connection))
{
}

DesktopPortalCamera::~DesktopPortalCamera()
{
    fail();
}

void DesktopPortalCamera::fail()
{
    stop();
    if (auto callback = std::exchange(m_callback, nullptr))
        callback(std::nullopt);
}

void DesktopPortalCamera::accessCamera(Function<void(std::optional<int>)>&& callback)
{
    fail();
    m_callback = WTF::move(callback);

    getProperty("IsCameraPresent"_s, [this](auto&& isPresent) {
        if (!isPresent || !g_variant_is_of_type(isPresent.get(), G_VARIANT_TYPE_BOOLEAN) || !g_variant_get_boolean(isPresent.get())) {
            fail();
            return;
        }

        request("AccessCamera"_s, [](auto& options) {
            return g_variant_new("(a{sv})", &options);
        }, [this](auto&&) {
            GVariantBuilder options;
            g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
            openPipeWireRemote(g_variant_new("(a{sv})", &options), [this](int fd) {
                std::exchange(m_callback, nullptr)(fd);
            });
        });
    });
}

RefPtr<DesktopPortalScreenCast> DesktopPortalScreenCast::create(Function<void(const String&)>&& didCloseSession)
{
    auto connection = sessionBus();
    if (!connection)
        return nullptr;
    return adoptRef(*new DesktopPortalScreenCast(WTF::move(connection), WTF::move(didCloseSession)));
}

DesktopPortalScreenCast::DesktopPortalScreenCast(GRefPtr<GDBusConnection>&& connection, Function<void(const String&)>&& didCloseSession)
    : DesktopPortal("org.freedesktop.portal.ScreenCast"_s, WTF::move(connection))
    , m_didCloseSession(WTF::move(didCloseSession))
{
    m_closedSignalId = g_dbus_connection_signal_subscribe(m_connection.get(), portalName.characters(), "org.freedesktop.portal.Session",
        "Closed", nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE, [](GDBusConnection*, const char*, const char* path, const char*, const char*, GVariant*, gpointer userData) {
            Ref { *static_cast<DesktopPortalScreenCast*>(userData) }->sessionClosed(String::fromUTF8(path));
        }, this, nullptr);
}

DesktopPortalScreenCast::~DesktopPortalScreenCast()
{
    g_dbus_connection_signal_unsubscribe(m_connection.get(), m_closedSignalId);
    fail();
}

void DesktopPortalScreenCast::sessionClosed(String&& path)
{
    if (path != m_sessionPath) {
        m_didCloseSession(path);
        return;
    }
    m_sessionPath = { };
    fail();
}

void DesktopPortalScreenCast::fail()
{
    stop();
    if (auto path = std::exchange(m_sessionPath, { }); !path.isNull())
        closeSession(path);
    if (auto callback = std::exchange(m_callback, nullptr))
        callback(std::nullopt);
}

void DesktopPortalScreenCast::closeSession(const String& path)
{
    g_dbus_connection_call(m_connection.get(), portalName.characters(), path.utf8().legacyCStringPointer(), "org.freedesktop.portal.Session",
        "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
}

void DesktopPortalScreenCast::selectSource(String&& site, Function<void(std::optional<PipeWireNodeData>&&)>&& callback)
{
    fail();
    m_site = WTF::move(site);
    m_callback = WTF::move(callback);

    auto sessionToken = createToken();
    m_sessionPath = objectPath("session"_s, sessionToken);
    request("CreateSession"_s, [&](auto& options) {
        g_variant_builder_add(&options, "{sv}", "session_handle_token", gVariantNewString(sessionToken.utf8()));
        return g_variant_new("(a{sv})", &options);
    }, [this](auto&&) {
        getProperty("version"_s, [this](auto&& version) {
            selectSources(version && g_variant_is_of_type(version.get(), G_VARIANT_TYPE_UINT32) && g_variant_get_uint32(version.get()) >= 2);
        });
    });
}

void DesktopPortalScreenCast::selectSources(bool canEmbedCursor)
{
    request("SelectSources"_s, [&](auto& options) {
        // FIXME: Maybe check this depending on the requested device type.
        g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(PipeWireOutputType::Monitor | PipeWireOutputType::Window));
        g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(false));
        // FIXME: Should be checked in the constraints.
        if (canEmbedCursor)
            g_variant_builder_add(&options, "{sv}", "cursor_mode", g_variant_new_uint32(2));
        return gVariantNew("(oa{sv})", m_sessionPath.utf8(), &options);
    }, [this](auto&&) {
        start();
    }, m_site.isEmpty() ? createToken() : createTokenNamingSite(m_site));
}

void DesktopPortalScreenCast::start()
{
    request("Start"_s, [&](auto& options) {
        return gVariantNew("(osa{sv})", m_sessionPath.utf8(), "", &options);
    }, [this](auto&& results) {
        openStream(results.get());
    });
}

void DesktopPortalScreenCast::openStream(GVariant* results)
{
    // The portal interface allows multiple streams but we care only about the first one.
    GUniqueOutPtr<GVariantIter> iter;
    GRefPtr<GVariant> stream;
    if (g_variant_lookup(results, "streams", "a(ua{sv})", &iter.outPtr()))
        stream = adoptGRef(g_variant_iter_next_value(iter.get()));
    if (!stream) {
        WTFLogAlways("Unable to retrieve display capture session data");
        fail();
        return;
    }

    uint32_t streamId;
    GRefPtr<GVariant> streamOptions;
    g_variant_get(stream.get(), "(u@a{sv})", &streamId, &streamOptions.outPtr());
    // The person picks a monitor or a window in the portal; report what they picked.
    uint32_t sourceType = PipeWireOutputType::Monitor;
    g_variant_lookup(streamOptions.get(), "source_type", "u", &sourceType);

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    openPipeWireRemote(gVariantNew("(oa{sv})", m_sessionPath.utf8(), &options), [this, streamId, isWindow = sourceType == PipeWireOutputType::Window](int fd) {
        auto nodeData = PipeWireNodeData(streamId);
        nodeData.fd = fd;
        nodeData.isWindow = isWindow;
        nodeData.path = std::exchange(m_sessionPath, { });
        nodeData.caps = adoptGRef(gst_caps_new_empty_simple("video/x-raw"));
        gst_caps_set_features_simple(nodeData.caps.get(), gst_caps_features_new("memory:DMABuf", nullptr));

#if GST_CHECK_VERSION(1, 24, 0)
        auto fourcc = gst_video_dma_drm_fourcc_from_format(GST_VIDEO_FORMAT_BGRA);
        auto drmFormat = GMallocString::unsafeAdoptFromUTF8(gst_video_dma_drm_fourcc_to_string(fourcc, 0));
        gst_caps_set_simple(nodeData.caps.get(), "format", G_TYPE_STRING, "DMA_DRM", "drm-format", G_TYPE_STRING, drmFormat.utf8(), nullptr);
#endif
        // Compositors without linear BGRA DMA-BUFs, such as umbriel on NVIDIA, still offer shared memory.
        gst_caps_append(nodeData.caps.get(), gst_caps_from_string("video/x-raw, format=(string){ BGRx, BGRA, RGBx, RGBA }"));
        std::exchange(m_callback, nullptr)(WTF::move(nodeData));
    });
}

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
