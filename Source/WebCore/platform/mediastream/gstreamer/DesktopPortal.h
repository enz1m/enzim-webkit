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

#pragma once

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER)

#include "PipeWireNodeData.h"
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <wtf/Forward.h>
#include <wtf/Function.h>
#include <wtf/Noncopyable.h>
#include <wtf/RefCountedAndCanMakeWeakPtr.h>
#include <wtf/RunLoop.h>
#include <wtf/glib/GRefPtr.h>
#include <wtf/text/WTFString.h>

namespace WebCore {

// One exchange with an xdg-desktop-portal interface at a time. Nothing here waits: a portal can take
// seconds to reply, and the person takes as long as they like with its dialog.
class DesktopPortal : public RefCountedAndCanMakeWeakPtr<DesktopPortal> {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(DesktopPortal);
    WTF_MAKE_NONCOPYABLE(DesktopPortal);
public:
    virtual ~DesktopPortal();

protected:
    DesktopPortal(ASCIILiteral, GRefPtr<GDBusConnection>&&);

    // Ends the exchange and answers its caller without a result.
    virtual void fail() = 0;
    // Forgets the exchange: no callback given to the functions below runs afterwards.
    void stop();

    // The reply is null when the portal refused the call or did not answer in time.
    void getProperty(ASCIILiteral name, Function<void(GRefPtr<GVariant>&&)>&&);

    using CreateParameters = Function<GVariant*(GVariantBuilder& options)>;
    // Calls back with the results of a granted request. Any other outcome fails the exchange.
    void request(ASCIILiteral method, NOESCAPE const CreateParameters&, Function<void(GRefPtr<GVariant>&&)>&&, const String& token = createToken());
    void openPipeWireRemote(GVariant* parameters, Function<void(int)>&&);

    static String createToken();
    String objectPath(ASCIILiteral kind, const String& token) const;

    const GRefPtr<GDBusConnection> m_connection;

private:
    using ReplyCallback = Function<void(GRefPtr<GVariant>&&, GRefPtr<GUnixFDList>&&)>;
    void call(ASCIILiteral interfaceName, ASCIILiteral method, GVariant* parameters, ReplyCallback&&);
    void didReceiveResponse(GVariant* parameters);
    void stopWaitingForResponse();

    ASCIILiteral m_interfaceName;
    GRefPtr<GCancellable> m_cancellable;
    String m_requestPath;
    unsigned m_responseSignalId { 0 };
    Function<void(GRefPtr<GVariant>&&)> m_responseCallback;
};

class DesktopPortalCamera final : public DesktopPortal {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(DesktopPortalCamera);
public:
    static RefPtr<DesktopPortalCamera> create();
    ~DesktopPortalCamera();

    // Calls back without a descriptor when there is no camera or access was refused.
    void accessCamera(Function<void(std::optional<int>)>&&);

private:
    explicit DesktopPortalCamera(GRefPtr<GDBusConnection>&&);

    void fail() final;

    Function<void(std::optional<int>)> m_callback;
};

class DesktopPortalScreenCast final : public DesktopPortal {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(DesktopPortalScreenCast);
public:
    enum PipeWireOutputType : uint32_t {
        Monitor = 1 << 0,
        Window = 1 << 1
    };

    // Calls back with the path of a session that the desktop ended after it was handed out.
    static RefPtr<DesktopPortalScreenCast> create(Function<void(const String&)>&& didCloseSession);
    ~DesktopPortalScreenCast();

    // Asks the person for a monitor or a window, naming the site if there is one. Takes the place of an unanswered earlier request.
    void selectSource(String&& site, Function<void(std::optional<PipeWireNodeData>&&)>&&);
    // Withdraws the unanswered request, if there is one.
    void cancel() { fail(); }
    void closeSession(const String& path);

private:
    DesktopPortalScreenCast(GRefPtr<GDBusConnection>&&, Function<void(const String&)>&&);

    void fail() final;
    void sessionClosed(String&& path);
    void selectSources(bool canEmbedCursor);
    void start();
    void openStream(GVariant* results);

    const Function<void(const String&)> m_didCloseSession;
    unsigned m_closedSignalId { 0 };
    Function<void(std::optional<PipeWireNodeData>&&)> m_callback;
    String m_sessionPath;
    String m_site;
};

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
