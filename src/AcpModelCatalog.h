/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ACP_MODEL_CATALOG_H
#define ACP_MODEL_CATALOG_H

#include "AcpProtocol.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>

// The models and effort levels an agent offers a new session: what the model
// and effort pickers list. Header-only, pure.
namespace AcpModelCatalog {

// The config option behind the effort / reasoning picker.
inline bool isEffortConfigOption(const AcpProtocol::AcpConfigOption &opt)
{
    const QString idLower = opt.id.toLower();
    const QString catLower = opt.category.toLower();
    const QString nameLower = opt.name.toLower();
    return idLower.contains(QLatin1String("effort")) || idLower.contains(QLatin1String("reasoning"))
        || catLower.contains(QLatin1String("thought")) || catLower.contains(QLatin1String("reasoning"))
        || nameLower.contains(QLatin1String("effort")) || nameLower.contains(QLatin1String("reasoning"));
}

// The config option behind the model picker (Claude Code, Codex).
inline bool isModelConfigOption(const AcpProtocol::AcpConfigOption &opt)
{
    return opt.id.toLower() == QLatin1String("model") || opt.category.toLower() == QLatin1String("model");
}

struct Choice
{
    QString value; // the id the agent takes
    QString name;  // what the picker shows
    bool operator==(const Choice &) const = default;
};

struct Catalog
{
    QList<Choice> models;
    QList<Choice> efforts;
    QString currentModel;  // what a new session starts on
    QString currentEffort;
    bool isEmpty() const { return models.isEmpty() && efforts.isEmpty(); }
    bool operator==(const Catalog &) const = default;
};

// From what session/new reports: the model config option when there is one,
// else the ACP model list; the effort config option's levels.
inline Catalog fromSession(const QList<AcpProtocol::AcpModelInfo> &models, const QString &currentModel,
                           const QList<AcpProtocol::AcpConfigOption> &configOptions)
{
    Catalog catalog;
    bool modelOption = false;
    for (const AcpProtocol::AcpConfigOption &opt : configOptions) {
        if (!modelOption && isModelConfigOption(opt)) {
            modelOption = true;
            catalog.currentModel = opt.currentValue.toString();
            for (const AcpProtocol::AcpConfigOptionChoice &c : opt.options)
                catalog.models.append({c.value, c.name.isEmpty() ? c.value : c.name});
        } else if (catalog.efforts.isEmpty() && isEffortConfigOption(opt)) {
            catalog.currentEffort = opt.currentValue.toString();
            for (const AcpProtocol::AcpConfigOptionChoice &c : opt.options)
                catalog.efforts.append({c.value, c.name.isEmpty() ? c.value : c.name});
        }
    }
    if (!modelOption) {
        catalog.currentModel = currentModel;
        for (const AcpProtocol::AcpModelInfo &m : models)
            catalog.models.append({m.id, m.name.isEmpty() ? m.id : m.name});
    }
    return catalog;
}

inline QJsonArray toJson(const QList<Choice> &choices)
{
    QJsonArray out;
    for (const Choice &c : choices)
        out.append(QJsonObject{{QStringLiteral("id"), c.value}, {QStringLiteral("name"), c.name}});
    return out;
}

inline QJsonObject toJson(const Catalog &catalog)
{
    return {{QStringLiteral("models"), toJson(catalog.models)},
            {QStringLiteral("efforts"), toJson(catalog.efforts)},
            {QStringLiteral("defaultModel"), catalog.currentModel},
            {QStringLiteral("defaultEffort"), catalog.currentEffort}};
}

} // namespace AcpModelCatalog

#endif // ACP_MODEL_CATALOG_H
