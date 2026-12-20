package main

import (
	"encoding/json"
	"testing"

	nbproto "github.com/netbirdio/netbird/client/proto"
)

func TestPeersFromNetBirdStatus_NilAndEmpty(t *testing.T) {
	for _, tc := range []struct {
		name string
		st   *nbproto.FullStatus
	}{
		{name: "nil status", st: nil},
		{name: "empty status", st: &nbproto.FullStatus{}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			got := peersFromNetBirdStatus(tc.st)
			if got == nil {
				t.Fatal("expected non-nil empty slice so JSON marshals as [] rather than null")
			}
			if len(got) != 0 {
				t.Fatalf("expected 0 peers, got %d", len(got))
			}
			raw, err := json.Marshal(got)
			if err != nil {
				t.Fatalf("json.Marshal failed: %v", err)
			}
			if string(raw) != "[]" {
				t.Fatalf("expected JSON [], got %s", string(raw))
			}
		})
	}
}

func TestPeersFromNetBirdStatus_MappingAndFallbacks(t *testing.T) {
	st := &nbproto.FullStatus{
		Peers: []*nbproto.PeerState{
			nil, // skipped safely
			{
				IP:         "100.64.1.10/16",
				Ipv6:       "fd00::10/64",
				Fqdn:       "alpha-node.netbird.selfhosted.",
				ConnStatus: "Connected",
			},
			{
				IP:         "",
				Ipv6:       "fd00::20/64",
				Fqdn:       "beta-node.netbird.selfhosted",
				ConnStatus: "Idle",
			},
			{
				IP:         "100.64.1.30",
				Fqdn:       "",
				ConnStatus: "Connecting",
			},
			{
				IP:         "100.64.1.40",
				Fqdn:       "unknown-state.netbird.selfhosted.",
				ConnStatus: "INVALID_PEER_CONNECTION_STATUS",
			},
			{
				IP:         "",
				Ipv6:       "",
				Fqdn:       "solo-host",
				ConnStatus: "Connected",
			},
		},
	}

	got := peersFromNetBirdStatus(st)
	if len(got) != 5 {
		t.Fatalf("expected 5 peers (nil skipped), got %d", len(got))
	}

	check := func(idx int, wantHost, wantDNS, wantIP string, wantOnline bool) {
		t.Helper()
		p := got[idx]
		if p.Backend != "netbird" {
			t.Errorf("peer[%d].Backend = %q, want %q", idx, p.Backend, "netbird")
		}
		if p.HostName != wantHost {
			t.Errorf("peer[%d].HostName = %q, want %q", idx, p.HostName, wantHost)
		}
		if p.DNSName != wantDNS {
			t.Errorf("peer[%d].DNSName = %q, want %q", idx, p.DNSName, wantDNS)
		}
		if p.MeshIP != wantIP {
			t.Errorf("peer[%d].MeshIP = %q, want %q", idx, p.MeshIP, wantIP)
		}
		if p.Online != wantOnline {
			t.Errorf("peer[%d].Online = %v, want %v", idx, p.Online, wantOnline)
		}
		if p.Tags == nil || len(p.Tags) != 0 {
			t.Errorf("peer[%d].Tags = %#v, want non-nil empty slice", idx, p.Tags)
		}
	}

	check(0, "alpha-node", "alpha-node.netbird.selfhosted", "100.64.1.10", true)
	check(1, "beta-node", "beta-node.netbird.selfhosted", "fd00::20", true)
	check(2, "100.64.1.30", "", "100.64.1.30", false)
	check(3, "unknown-state", "unknown-state.netbird.selfhosted", "100.64.1.40", false)
	check(4, "solo-host", "solo-host", "", true)
}
