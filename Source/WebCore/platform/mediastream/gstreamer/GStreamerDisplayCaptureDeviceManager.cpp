/*
 * Copyright (C) 2018 Metrological Group B.V.
 * Author: Thibault Saunier <tsaunier@igalia.com>
 * Author: Alejandro G. Castro <alex@igalia.com>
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

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
#include "GStreamerCaptureDeviceManager.h"

#include "GStreamerCommon.h"
#include "GStreamerVideoCaptureSource.h"
#include "PipeWireCaptureDevice.h"
#include <wtf/UUID.h>

namespace WebCore {

GStreamerDisplayCaptureDeviceManager& GStreamerDisplayCaptureDeviceManager::singleton()
{
    static NeverDestroyed<GStreamerDisplayCaptureDeviceManager> manager;
    return manager;
}

GStreamerDisplayCaptureDeviceManager::GStreamerDisplayCaptureDeviceManager() = default;

GStreamerDisplayCaptureDeviceManager::~GStreamerDisplayCaptureDeviceManager()
{
    for (auto& sourceId : m_sessions.keys())
        stopSource(sourceId);
}

void GStreamerDisplayCaptureDeviceManager::computeCaptureDevices(CompletionHandler<void()>&& callback)
{
    m_devices.clear();

    CaptureDevice screenCaptureDevice(createVersion4UUIDString(), CaptureDevice::DeviceType::Screen, "Capture Screen"_s);
    screenCaptureDevice.setEnabled(true);
    m_devices.append(WTF::move(screenCaptureDevice));
    callback();
}

CaptureSourceOrError GStreamerDisplayCaptureDeviceManager::createDisplayCaptureSource(const CaptureDevice& device, MediaDeviceHashSalts&& hashSalts, const MediaConstraints* constraints)
{
    const auto it = m_sessions.find(device.persistentId());
    if (it != m_sessions.end()) {
        auto& session = *it->value;
        PipeWireCaptureDevice pipewireCaptureDevice { session.node, device.persistentId(), session.node.isWindow ? CaptureDevice::DeviceType::Window : device.type(), device.label(), device.groupId() };
        auto result = GStreamerVideoCaptureSource::createPipewireSource(WTF::move(pipewireCaptureDevice), WTF::move(hashSalts), constraints);
        session.source = result.captureSource.get();
        return result;
    }

    return CaptureSourceOrError({ { }, MediaAccessDenialReason::PermissionDenied });
}

void GStreamerDisplayCaptureDeviceManager::selectCaptureSource(CompletionHandler<void()>&& callback)
{
    ensureGStreamerInitialized();

    if (!m_portal)
        m_portal = DesktopPortalScreenCast::create([this](auto& path) { sessionClosed(path); });
    if (!m_portal) {
        callback();
        return;
    }

    m_portal->selectSource(std::exchange(m_requestingSite, { }), [this, callback = WTF::move(callback)](auto&& nodeData) mutable {
        if (nodeData) {
            // The devices may have been enumerated again while the person was choosing.
            computeCaptureDevices([] { });
            m_sessions.add(m_devices.first().persistentId(), makeUnique<Session>(WTF::move(*nodeData)));
        }
        callback();
    });
}

void GStreamerDisplayCaptureDeviceManager::discardCaptureSource(const String& persistentID)
{
    if (!persistentID.isEmpty())
        stopSource(persistentID);
    else if (RefPtr portal = m_portal)
        portal->cancel();
}

void GStreamerDisplayCaptureDeviceManager::stopSource(const String& persistentID)
{
    if (!m_portal) [[unlikely]]
        return;

    if (auto session = m_sessions.take(persistentID))
        m_portal->closeSession(session->node.path);
}

void GStreamerDisplayCaptureDeviceManager::sessionClosed(const String& path)
{
    // The desktop ends a share when the shared window goes away or the person stops it there.
    for (auto& [sourceId, session] : m_sessions) {
        if (session->node.path != path)
            continue;
        RefPtr source = session->source.get();
        m_sessions.remove(sourceId);
        if (source)
            static_cast<GStreamerVideoCaptureSource&>(*source).displaySessionClosed();
        return;
    }
}

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
