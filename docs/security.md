# Security model

The system holds credentials for a personal mailbox, a calendar and a paid API, and it is reachable through a public relay. This document lists the assets, the trust boundaries and how each threat is handled. Design rationale for individual controls is in [design-decisions.md](design-decisions.md).

## Assets

| Asset | Held by | Protection |
|---|---|---|
| Gmail app passwords (one per account) | Board only | Sealed in flash with an eFuse-derived key; each revocable from its own Google account |
| iCloud app-specific password | Board; PC timetable tool | Sealed on the board; revocable from the Apple account |
| Anthropic API key (board) | Board only | Sealed; separate workspace with a monthly limit; daily cap in firmware |
| Relay shared secret | Board and relay | Sealed on the board; relay config lives outside the web root |
| Discord bot token | Relay only | Relay config outside the web root, generated at upload time and never committed |
| Azure Speech and Voice Monkey keys | Relay only | As above; the board never holds them |
| Firmware signing key | Developer PC only | Readable only by the developer's account; never uploaded or printed |
| About-me notes | Board (sealed) and PC | Sent only to the Claude API, and only for drafts to known correspondents; never to Discord |

All configuration is supplied through a local `.env` file that is excluded from version control. `.env.example` documents every setting with empty values.

## Trust boundaries

```mermaid
flowchart LR
    subgraph Trusted["Trusted"]
        Board["Mail board"]
        PC["Developer PC"]
    end
    subgraph SemiTrusted["Semi-trusted: can read and delay, cannot act"]
        Relay["Shared PHP hosting"]
        Discord["Discord"]
    end
    subgraph Untrusted["Untrusted input"]
        Mail["Incoming email"]
        Web["Web pages and PDFs"]
    end
    subgraph Services["Third-party services"]
        Claude["Claude API"]
        Gmail["Gmail"]
        ICloud["iCloud"]
    end

    Mail --> Board
    Web --> Board
    Board <--> Relay
    Relay <--> Discord
    Board <--> Claude
    Board <--> Gmail
    Board <--> ICloud
    PC <-->|"USB only"| Board
```

## Threats and mitigations

| Threat | Mitigation |
|---|---|
| A hostile email instructs the model to leak data or take an action | Email is wrapped in markers and declared untrusted in every prompt. Models have no tools. Every effect (send, calendar write, mute) needs a verified user press. Personal context is added only for replies to addresses the user has written to, checked against the reply address rather than the From header. |
| Text from an email injects mentions, links or formatting into Discord | The board escapes all content before sending; the relay builds embeds from fields, not raw markdown. |
| Someone forges requests to the relay | HMAC-SHA256 over timestamp, nonce, endpoint and body; five-minute window; used signatures are remembered. |
| The relay hosting is compromised | The board re-verifies Discord's Ed25519 signature, user ID, application ID, age and uniqueness of every press. A compromised relay can read and delay messages but cannot send mail, change the calendar or push firmware. |
| Malicious firmware is served | Ed25519-signed manifest checked against a key compiled into the firmware; newer versions only; size and SHA-256 must match; probation with automatic rollback. |
| The board is stolen | Secrets are sealed with a key that never leaves the chip's eFuse. The API key has spending limits. Every credential can be revoked independently in about a minute. |
| A bug causes runaway API spending | One request at a time; a daily cap kept in flash; a monthly workspace limit; a `/pause` command. |
| The board crashes on a specific email | Crash notes in RTC memory identify the email; after two crashes it is skipped and reported instead of looping. |
| Network attacker between the board and a service | All connections use TLS with certificate validation against a pinned set of root CAs (`esp32/src/certs.h`). The board opens no listening TCP ports; its only listening socket is the receive-only DHCP listener of the Wi-Fi watch. |
| A sent reply contains a placeholder or wrong content | Drafts with placeholders cannot be sent; sending needs two presses; the board sends only the exact draft it saved, to the address it answers, after confirming the draft in Gmail is unchanged. |

## Known limitations

- **Physical attack with custom firmware.** Someone with the board could flash their own firmware over USB and use the chip's HMAC key. Secure boot would prevent this but permanently locks USB flashing, so it is deferred.
- **Plain-text secrets on the PC.** The `.env` file on the developer's PC holds the secrets unencrypted; the PC is assumed to be trusted.
- **Discord is not end-to-end encrypted.** Alerts carry only the sender, the subject and a one-line summary. Reply drafts show their full text, which anyone with access to the private channel can read.
- **Alert calls trust the relay for their words.** A compromised relay could make the PC phone the owner with misleading text. It cannot choose the number, and the PC's hourly call cap still applies.
- **The Wi-Fi watch trusts the local network.** Anyone on the Wi-Fi can forge a DHCP request and cause a false alert, and a device whose owner turns on a new random address per connection appears as a new unknown device each time. The listening socket (UDP 67) only receives; it never answers.
- **The app password grants full mailbox access.** This is the cost of avoiding a cloud OAuth project; it is limited by the controls above.

## Reporting

This is a personal project. If you find a security issue, please open a GitHub issue without exploit details and ask for a private contact.
