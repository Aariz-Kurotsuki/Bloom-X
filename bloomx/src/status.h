/* status.h — `bloomx --status` / `--status --json`.
 *
 * Constellation interface: BloomX publishes a small versioned status file
 * ($BLOOMX_STATE_DIR, else $XDG_STATE_HOME/bloomx, else
 * $HOME/.local/state/bloomx/status.json) written atomically via rename(),
 * and lists any neighbour project that publishes status.json next to it.
 * Neighbours are optional: a missing state root or unreadable neighbour
 * file never fails the command. */
#ifndef BLOOMX_STATUS_H
#define BLOOMX_STATUS_H

/* Print status (text or one-line JSON) and publish the state file.
   Returns the process exit code (0; publish problems are reported on
   stderr and shown in the output, never fatal). */
int bloomx_status_command(int json);

#endif
