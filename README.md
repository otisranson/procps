[![pipeline status](https://gitlab.com/procps-ng/procps/badges/master/pipeline.svg)](https://gitlab.com/procps-ng/procps/-/commits/master)
[![Latest Release](https://gitlab.com/procps-ng/procps/-/badges/release.svg)](https://gitlab.com/procps-ng/procps/-/releases)

procps
======

> This is a personal fork of [procps-ng](https://gitlab.com/procps-ng/procps).
> It adds [information theory views](#information-theory-in-top) to `top`;
> the other utilities are unchanged.

procps is a set of command line and full-screen utilities that provide
information out of the pseudo-filesystem most commonly located at /proc.
This filesystem provides a simple interface to kernel data structures.
The utilities provided by procps focus on the structures that describe
processess running on the system.

The following utilities are provided by procps:
* *free* - Report the amounts of free and used memory in the system
* *hugetop* - Report hugepage usage of processes and the system as a whole
* *kill* - Send a signal to a process based on PID
* *pgrep* - List processes based on name or other attributes
* *pkill* - Send a signal to a process based on name or other attributes
* *pmap* - Report the memory map of a process
* *ps* - Report process information including PID and resource usage
* *pwdx* - Report the current working directory of a process
* *skill* - Obsolete version of pgrep/pkill
* *slabtop* - Display kernel slab cache information in real time
* *snice* - Renice a process
* *sysctl* - Read or write kernel parameters at run-time
* *tload* - Graphical representation of system load average
* *top* - Dynamic real-time view of running processes
* *uptime* - Display how long the system has been running
* *vmstat* - Report virtual memory statistics
* *w* - Report logged in users and what they are doing
* *watch* - Execute a program periodically, showing output fullscreen

## Information theory in top
Press `D` in `top` to cycle through views ported from, and building on,
[SmartWatcher](https://github.com/otisranson/SmartWatcher). Processes are
grouped by systemd service, or by program for login sessions.

1. **Split** - cpu charts of the busiest services, above the task list
2. **Full screen** - charts for up to 8 services
3. **Who talks to whom** - a graph of socket connections
4. **Who drives whom** - a graph of which service's drift predicts another's
5. **Who shares information with whom** - pairs of services, compared by the second
6. **Off** - the usual `top`

```
 follower and leader  leader leads
   mutual                             0.00 [                                        ] 0% of follower
   directed follower > leader         0.02 [#                                       ] 0.00 from the past
   directed leader > follower         0.80 [################################        ] 0.79 from the past
```

Here one test program repeats another's activity a second later. They share
nothing within the same second, yet directed information finds the link.

| Measure | What it tells you |
|---|---|
| Entropy | How varied a service's cpu use was within a minute |
| Jensen-Shannon divergence | How far a minute has drifted from the service's usual |
| Mutual information | How much two services' activity overlaps in the same second |
| Directed information | How much one service's present and previous second say about another |
| Transfer entropy | The part of that which is due to the past alone |
| Conditional mutual information | What two services still share once a third is known |
| Total correlation | How much the busiest services share as a group |

Good to know:
* Sampling starts when `D` is first pressed. Shared information needs 2 minutes
of history, drift needs 5 and "who drives whom" needs 8.
* Shared information looks at cpu use only, as above or below each service's
own median, with a memory of one second.
* These are statistical links, not proof that one service causes another's
activity. Links that look like chance are hidden, but a few can slip through.
* Connections of other users' processes can only be seen by root.

To build and try it without installing anything (this needs autoconf, automake,
autopoint, gettext, libtool and the ncurses development package):

```
./autogen.sh
./configure
make src/top/top
./src/top/top
```

The calculations are in `src/top/drift.c` and `src/top/inform.c`. To test them:

```
make src/tests/test_drift && ./src/tests/test_drift
```

## Reporting Bugs
The information theory views are not part of procps-ng, so please don't report
problems with them there. For anything else:

There are three ways to submit bugs or feature requests:

1. Your Linux distribution's bug reporter. If you are using Linux distribution
packages your first port of call is their bug tracker. This is because each
distribution has their own patches and way of dealing with bugs. Also bug
reporting often does not need any subscription to websites.
2. GitLab Issues - To the left of this page is the issue tracker. You can report
bugs here.
3. Email list - We have an email list (see below) where you can report bugs.
A shortcoming of this method is that such bug reports often get lost and cannot
be tracked. This is especially problematic when the report conerns something
that will take time to resolve.

If you need to report bugs, there is more details on the
[Bug Reporting](https://gitlab.com/procps-ng/procps/-/blob/master/doc/bugs.md)
page.

## Email List
The email list for the developers and users of procps is found at
http://www.freelists.org/archive/procps/
This email list discusses the development of procps and is used by distributions
to also forward or discuss bugs.
