/*
    SPDX-FileCopyrightText: 2026 KDE Contributors

    SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
*/

#pragma once

#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QSize>

#include <cstdint>
#include <limits>
#include <memory>

#include "kpipewire_export.h"

class KPIPEWIRE_EXPORT VulkanUtils
{
    // Utility struct to tag constructor as private while still allowing it to
    // be used by make_shared().
    struct Private {
    };

public:
    enum class Profile {
        H264Baseline,
        H264Main,
        H264High,
        HEVCMain,
        AV1Main,
    };

    VulkanUtils(Private);
    ~VulkanUtils();

    bool supportsProfile(Profile profile) const;
    bool supportsAnyVideoEncode() const;

    QByteArray devicePath() const;
    int deviceIndex() const;

    QSize minimumSize(Profile profile) const;
    QSize maximumSize(Profile profile) const;

    bool supportsModifier(uint32_t format, uint64_t modifier) const;

    static std::shared_ptr<VulkanUtils> instance();

private:
    struct ProfileCapabilities {
        bool supported = false;
        QSize minSize;
        QSize maxSize = QSize{std::numeric_limits<int>::max(), std::numeric_limits<int>::max()};
    };

    void probeDevice(const QByteArray &renderNode);

    QByteArray m_devicePath;
    int m_deviceIndex = -1;
    QHash<Profile, ProfileCapabilities> m_profiles;
    QHash<uint32_t, QSet<uint64_t>> m_supportedModifiers;
};
