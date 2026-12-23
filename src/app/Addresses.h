#pragma once

#include "core/Connection.h"

#include <QByteArray>
#include <QString>

#include <optional>

// On failure the result is empty and *error says why

std::optional<rdc::Connection> connectionFromAddress(const QString& text, rdc::Protocol fallback, QString* error);

// Saved passwords in them are machine-encrypted, so not read
std::optional<rdc::Connection> connectionFromFile(const QString& path, QString* error);

// Empty if not a MAC address
QByteArray magicPacket(const QString& mac);

// ip's MAC address in a neighbour table: Linux's /proc/net/arp, or `arp -a`'s output on Windows and macOS.
// As 00:11:22:33:44:55; empty when ip isn't there or not resolved
QString macFromNeighbours(const QString& table, const QString& ip);

// The folder in a terminal title as "user@host: ~/dir" (many prompts set it); ~ is home. Empty if none.
QString titleFolder(const QString& title, const QString& home);

// For a POSIX shell's command line: as is when nothing in it is special, else in single quotes
QString shellQuoted(const QString& path);
