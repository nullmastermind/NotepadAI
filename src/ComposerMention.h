/*
 * This file is part of Notepad Next.
 * Copyright 2026 NotepadAI contributors
 *
 * Notepad Next is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef COMPOSER_MENTION_H
#define COMPOSER_MENTION_H

#include <QString>
#include <QStringList>

#include <optional>

// "@name" mentions in the chat composer (team members). Header-only, pure.
namespace ComposerMention {

// A mention name character: what team member names are made of ([a-z0-9_-],
// upper case accepted as typed).
inline bool isNameChar(QChar c)
{
    const char16_t u = c.unicode();
    return (u >= u'a' && u <= u'z') || (u >= u'A' && u <= u'Z') || (u >= u'0' && u <= u'9') || u == u'_'
        || u == u'-';
}

// An "@" starts a mention only at the start of the text or after a character
// that cannot be part of a word or address ("a@b.com" is no mention).
inline bool startsMention(const QString &text, qsizetype at)
{
    if (at < 0 || at >= text.size() || text.at(at) != QLatin1Char('@'))
        return false;
    if (at == 0)
        return true;
    const QChar before = text.at(at - 1);
    return !isNameChar(before) && before != QLatin1Char('@') && before != QLatin1Char('.');
}

struct Token
{
    qsizetype at = -1; // index of the '@'
    QString prefix;    // what follows it up to the cursor
};

// The mention being typed: the cursor sits right after "@" plus name characters.
inline std::optional<Token> tokenAt(const QString &text, qsizetype cursor)
{
    if (cursor < 1 || cursor > text.size())
        return std::nullopt;
    qsizetype i = cursor;
    while (i > 0 && isNameChar(text.at(i - 1)))
        --i;
    if (i < 1 || !startsMention(text, i - 1))
        return std::nullopt;
    return Token{i - 1, text.mid(i, cursor - i)};
}

// The names of `names` mentioned in `text` (case-insensitive, whole name),
// each once, in order of first mention. Linear in the text.
inline QStringList mentioned(const QString &text, const QStringList &names)
{
    QStringList out;
    if (names.isEmpty())
        return out;
    for (qsizetype at = text.indexOf(QLatin1Char('@')); at >= 0; at = text.indexOf(QLatin1Char('@'), at + 1)) {
        if (!startsMention(text, at))
            continue;
        qsizetype end = at + 1;
        while (end < text.size() && isNameChar(text.at(end)))
            ++end;
        if (end == at + 1)
            continue;
        const QString word = text.mid(at + 1, end - at - 1).toLower();
        if (names.contains(word) && !out.contains(word))
            out.append(word);
    }
    return out;
}

} // namespace ComposerMention

#endif // COMPOSER_MENTION_H
