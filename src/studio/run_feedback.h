// How the end of a run is explained to the user.
#pragma once
#include <QString>

struct Failure {
    QString heading; // "没有启动", for the title
    QString summary; // what happened and what helps, only as far as that is certain
    QString reason;  // the words of the program itself
    QString detail;
    bool known = true; // whether `summary` names the cause
};
// Reads the report and the log at `base` that prepareLaunch chose.
Failure describeExit(const QString &base, int code, bool crashed);
