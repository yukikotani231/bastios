//go:build tools

// The programs the Go lane's Tailscale case runs (tun.sh), as imports, so
// that go.mod pins them.
package tools

import (
	_ "tailscale.com/cmd/tailscale"
	_ "tailscale.com/cmd/tailscaled"
)
