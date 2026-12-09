# Security policy

## Supported versions

cerveur is before 1.0: only the latest minor release gets security fixes.

| Version | Security fixes |
|---|---|
| 0.5.x | yes |
| 0.4.x and older | no: upgrade to 0.5 |

A fix is released as a new patch version (0.5.1, 0.5.2, ...) with a GitHub
security advisory that says which versions are affected and what changed.

## Reporting a vulnerability

Please report it privately, not in a public issue or pull request:

1. Go to the repository's **Security** tab and choose **Report a
   vulnerability**
   (<https://github.com/mancap314/cerveur/security/advisories/new>).
2. Say what an attacker can do, and how: the request bytes (a script or a
   `curl` command is ideal), the command line the server was started with,
   the version or commit, and the platform (Linux or Windows, compiler).
3. If the problem is in llhttp or STC rather than in cerveur's use of them,
   report it to that project too.

Anything that lets a client crash the server, read or corrupt memory, get a
request past a proxy that would have refused it (request smuggling), pass as
another client address, forge log lines, or use far more server resources
than a limit should allow is in scope. [docs/THREAT_MODEL.md](docs/THREAT_MODEL.md)
says what the server defends against and what it leaves to the proxy or the
application.

## What happens after a report

cerveur is maintained by one person, so these are targets, not guarantees:

- **Within 7 days:** an answer saying whether the report is confirmed, and
  questions if it isn't clear.
- **Within 30 days of confirming it:** a fix, or a plan with a date if the fix
  needs longer. You see the fix in the private advisory before it is
  published, and can check that it works.
- **Disclosure:** the advisory and the fixed release are published together.
  The details are made public at the latest 90 days after the report, fixed or
  not, unless we agree otherwise. A CVE is requested through GitHub for
  anything that affects a release.
- **Credit:** in the advisory and the CHANGELOG, under the name you choose,
  unless you'd rather not be named.
