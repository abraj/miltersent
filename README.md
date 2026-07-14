# miltersent

`miltersent` is a Postfix milter that transparently creates a copy of every
**successfully submitted, authenticated** outgoing e-mail in the sender's
**Sent** mailbox — without changing Postfix's normal mail-handling behaviour.

It is designed to sit *after* [`milterfrom`](https://github.com/mvonbuelow/milterfrom)
in the milter chain:

1. An SMTP client connects to `smtp.example.com:465`, authenticates using Dovecot
   SASL, and submits a message.
2. `milterfrom` first compares the envelope sender (`MAIL FROM`) with the sender
   specified in the message's `From:` header. If they don't match for the
   authenticated user, the transaction is rejected immediately and `miltersent`
   is **never invoked**.
3. If the sender check passes, `miltersent` receives the complete message,
   reconstructs the original RFC 5322 e-mail, and invokes:

   ```
   dovecot-lda -d <authenticated-user> -m Sent
   ```

   to perform an additional **local** delivery into that user's Sent mailbox.
4. This delivery is completely independent of Postfix's normal mail flow.
   After `miltersent` finishes — **even if the local delivery fails** — it always
   returns `SMFIS_ACCEPT`, so Postfix continues queuing and delivering the
   original message exactly as it would have without the milter (whether that
   means relaying it onward, e.g. to a smarthost like AWS SES, or delivering it
   directly to the recipient).

`miltersent` is a purely passive observer: it does not modify the message, alter
recipients, or interfere with the primary mail delivery pipeline.

## Dependencies (as Debian/Ubuntu package names)
* `git cmake make gcc`
* `libmilter1.0.1 libmilter-dev`
* `dovecot-lda` (provided by the `dovecot-core` package) at runtime

## Build and install (Ubuntu)

> **Note:** libmilter is Linux-only in practice. Even though the sources may be
> edited on a non-Linux machine (e.g. macOS or Windows), they must be
> **compiled on the Ubuntu machine** (or an Ubuntu container / VM). The full
> command list is in [`Compile commands (Ubuntu)`](#compile-commands-ubuntu) below.

```bash
mkdir build
cd $_
cmake -DWITH_SYSTEMD=ON ..
make
sudo make install        # installs the executable and the systemd unit
sudo systemctl daemon-reload
```

If you wish to install to a custom directory:

```bash
cmake -DWITH_SYSTEMD=ON -DCMAKE_INSTALL_PREFIX=/tmp/your/path ..
```

## Compile commands (Ubuntu)

Run **all** of these on a Ubuntu machine:

```bash
# 1. Install build + runtime dependencies
sudo apt-get update
sudo apt-get install -y git cmake make gcc libmilter-dev dovecot-core

# 2. Get the sources (or copy them over from wherever you edited them)
git clone https://github.com/abraj/miltersent.git
cd miltersent

# 3. Configure and build with CMake
mkdir -p build
cd build
cmake -DWITH_SYSTEMD=ON ..
make

# 4. Install the binary + systemd unit
sudo make install
sudo systemctl daemon-reload
```

If you prefer to skip CMake, you can compile the single source file directly:

```bash
sudo apt-get install -y gcc libmilter-dev
gcc -O2 -Wall -o miltersent src/miltersent.c -lmilter -lpthread
```

## Configure (on a systemd + Postfix environment)

Add a dedicated user for the milter and give Postfix access to its socket:

```bash
sudo groupadd miltersent
sudo useradd -g miltersent -s /bin/false -d /var/spool/postfix/miltersent miltersent
sudo adduser postfix miltersent
sudo mkdir -p /var/spool/postfix/miltersent
sudo chown miltersent:miltersent /var/spool/postfix/miltersent
```

> **Important — delivery permissions:** `dovecot-lda` must be able to deliver
> into each user's mailbox. If mailboxes are owned by a single vmail user, run
> `miltersent` as that user (`-u vmail -g vmail`). If mailboxes are per-system-user,
> `dovecot-lda` typically needs to be setuid or `miltersent` must run with enough
> privilege to switch to the target user. Match `-u`/`-g` (and the systemd unit)
> to your Dovecot delivery setup.

Configure Postfix to use the milter. `miltersent` should come **after**
`milterfrom` so the sender check runs first:

```bash
sudo postconf -e "smtpd_milters = unix:/milterfrom/milterfrom, unix:/miltersent/miltersent"
sudo postconf -e "non_smtpd_milters = unix:/milterfrom/milterfrom"
```

(Adjust the socket paths to whatever you actually use. The `unix:/miltersent/...`
prefix is relative to `/var/spool/postfix`.)

> **Note:** `smtpd_milters` covers mail received over SMTP (including
> authenticated submission), while `non_smtpd_milters` covers mail injected
> locally via the `sendmail` command / `pickup` (cron, scripts, etc.).
> `miltersent` only ever acts on **SASL-authenticated** messages, which never
> arrive over the non-SMTP path, so it is intentionally left out of
> `non_smtpd_milters` — only `milterfrom` is listed there (to keep its
> anti-spoofing check active for locally-injected mail).

Because the Sent copy only makes sense for authenticated *submission* clients,
put the milter on the submission service(s) your clients use in `master.cf`
rather than on the inbound `smtpd`:

* `submission` — port 587 (STARTTLS)
* `submissions` — port 465 (implicit TLS, formerly known as `smtps`)

Add it to whichever one(s) you run, e.g.:

```
submissions     inet  n       -       y       -       -       smtpd
  -o smtpd_milters=unix:/milterfrom/milterfrom,unix:/miltersent/miltersent
```

Start everything:

```bash
sudo systemctl enable miltersent
sudo systemctl start miltersent
sudo systemctl restart postfix
```

## Run

To start the daemon directly (remove `-d` to run in the foreground):

```bash
miltersent -u miltersent -g miltersent -m 002 -d \
  -p /var/run/miltersent.pid \
  -s /var/spool/postfix/miltersent/miltersent
```

### Options

```
-s socketfile  milter socket to listen on (required)
-p pidfile     write process ID to pidfile
-d             daemonize to background and exit
-m mask        umask for the socket file (e.g. 002)
-u userid      switch to this user after startup
-g groupid     switch to this group after startup
-L path        path to dovecot-lda (default: /usr/lib/dovecot/dovecot-lda)
-M mailbox     target mailbox name (default: Sent)
-v             print version and exit
```

## How it works

* Only messages from **authenticated** clients (SASL `{auth_type}` present) are
  copied. The authenticated login name comes from the milter macro
  `{auth_authen}`.
* Headers are reconstructed as `Name: value\r\n`, followed by a blank line and
  the body streamed verbatim, giving `dovecot-lda` a faithful RFC 5322 message.
* The message is piped to `dovecot-lda -d <user> -m Sent` in a forked child.
* The SMTP result is **always** `SMFIS_ACCEPT`; delivery failures are only
  logged (to the `mail` syslog facility) and never affect the original message's
  delivery.
