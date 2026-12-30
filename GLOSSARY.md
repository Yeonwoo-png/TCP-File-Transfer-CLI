# TCP File Transfer CLI

The terms used in this project, a LAN file transfer service in which each user stores and retrieves private files.

## Language

### Transfers

**Transfer**:
One admitted upload or download, from admission until everything it holds is released. It can outlive its connection.
_Avoid_: Job, stream

**Slot**:
The right to run one transfer, taken from a limit shared by all users.
_Avoid_: Worker, connection

**Window**:
A stretch of client time in which a transfer must make its minimum progress.
_Avoid_: Timeout, deadline

**Minimum progress**:
The amount of file data that must move within one window to earn the next.
_Avoid_: Quota, credit

**Server wait**:
Time in which the client can do nothing because the server is not ready. It does not count toward a window.
_Avoid_: Stall, which the client causes

### Work

**Storage job**:
One piece of a request's work that can wait for the disk, such as a write, a publication or a LIST.
_Avoid_: Task, disk job

**Identity job**:
One piece of work that only asks who a user is or whether they are still allowed.
_Avoid_: Auth job, login job

**Share**:
The number of storage jobs one user may have running at once.
_Avoid_: Quota, slot

### Storage

**Promised space**:
Disk space set aside for the part of an admitted upload that has not been written yet.
_Avoid_: Reservation, which holds a name

### Authorization

**Revoked**:
The definite answer that a session's user was revoked or its token replaced.
_Avoid_: Denied, forbidden

**Unknown authorization**:
The absence of an answer about a session, because the user database could not be read. Distinct from an unknown outcome.
_Avoid_: Denied, failed login

**Unknown outcome**:
An upload whose publication the client can neither confirm nor rule out.
_Avoid_: Failed upload

**Uncertain upload**:
An upload whose commit the server itself cannot yet confirm or rule out.
_Avoid_: Unknown outcome, which is the client's view
