#pragma once

#include <QStringList>

// Returns true if argv is a headless CLI command (does not need a display).
bool isCliCommand(int argc, char *argv[]);

// Runs the CLI command using a QCoreApplication and returns the process exit code.
int runCli(int argc, char *argv[]);
