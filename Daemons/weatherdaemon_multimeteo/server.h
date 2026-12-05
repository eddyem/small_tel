/*
 * This file is part of the weatherdaemon project.
 * Copyright 2025 Edward V. Emelianov <edward.emelianoff@gmail.com>.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

// maximal amount of simultaneous clients connected
#define MAX_CLIENTS     (30)
// timeout (s) of inactive client (TODO!)
//#define CLIENT_TIMEOUT  (30)
// maximal connections frequency from one IP address per minute (not much than twice)
#define MAX_CONN_FREQ   (2)

#include <signal.h>

extern volatile sig_atomic_t exitjob, forbidobs, permitobs;

int start_servers(const char *netnode, const char *sockpath);
