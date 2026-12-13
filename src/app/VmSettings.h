#pragma once

#include <QDateTime>
#include <QString>

struct VmSnapshot {
    QString name, description;
    QDateTime created;
    bool memory = false;  // its running state too: reverting resumes it
    bool current = false; // the one it runs from
};

enum class SnapshotOp { Take, Revert, Delete, Edit }; // Edit: its description
