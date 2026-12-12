package main

// mesh_up after a failed Up (a timeout while the control server was unreachable)
// must not start a second tsnet.Server on the same state dir: the first keeps
// running and retrying in the background, and owns the node's identity.

import "testing"

func TestServerIsCreatedOnceAndReusedAfterAFailedUp(t *testing.T) {
	n := &node{hostname: "erpl-gw-x", authKey: "k", stateDir: t.TempDir(), ephemeral: true,
		controlURL: "http://control.invalid"}
	first, err := n.server()
	if err != nil {
		t.Fatal(err)
	}
	if first.Hostname != "erpl-gw-x" || first.AuthKey != "k" || first.Dir != n.stateDir || !first.Ephemeral ||
		first.ControlURL != "http://control.invalid" {
		t.Fatalf("server built from the wrong options: %+v", first)
	}
	again, err := n.server()
	if err != nil {
		t.Fatal(err)
	}
	if again != first {
		t.Fatal("a second mesh_up built a second tsnet.Server for the same node")
	}
}
