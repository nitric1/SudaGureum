# SudaGureum

SudaGureum is an IRC client and web server designed to stay connected to IRC on your own server so you can read messages in your browser after you've been away.

## Setup

Copy [SudaGureum.conf.example](SudaGureum.conf.example) to a local configuration file. Configure the IRC server, TLS, nickname and channel, the local `user_id`, HTTPS certificate and private key, and writable data and log directories. Relative paths are resolved from the process working directory. IRC text uses UTF-8.

Start the server:

```text
SudaGureum --config <file>
```

Open `https://localhost:44444/`, or use your server's hostname remotely. Use a certificate trusted by the browser. Stop with Ctrl+C, Ctrl+Break on Windows, or SIGTERM on systems that support it.

## Testing

Integration tests require Python 3, OpenSSL on PATH, and an unused HTTPS port 44444. They use temporary data directories and local IRC fixtures. Run them sequentially:

```text
python Test/stage1_integration.py <executable>
```

## Plans

See the [0.1 product plan](Docs/product-plan-0.1.md) and [implementation plan](Docs/implementation-plan-0.1.md).
