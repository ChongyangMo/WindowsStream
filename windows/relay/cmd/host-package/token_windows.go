//go:build windows && hostpackage

package main

import (
	"fmt"
	"os/exec"
	"syscall"
	"unsafe"

	"golang.org/x/sys/windows"
)

func hasAdminRights(token windows.Token) (bool, error) {
	groups, err := token.GetTokenGroups()
	if err != nil {
		return false, err
	}
	for _, group := range groups.AllGroups() {
		if group.Attributes&windows.SE_GROUP_ENABLED != 0 && group.Sid.IsWellKnown(windows.WinBuiltinAdministratorsSid) {
			return true, nil
		}
	}
	return false, nil
}

func startAsStandard(executable string) error {
	const saferScopeUser, saferNormalUser, saferOpen = 2, 0x20000, 1
	api := windows.NewLazySystemDLL("advapi32.dll")
	var level uintptr
	ok, _, err := api.NewProc("SaferCreateLevel").Call(saferScopeUser, saferNormalUser, saferOpen, uintptr(unsafe.Pointer(&level)), 0)
	if ok == 0 {
		return err
	}
	defer api.NewProc("SaferCloseLevel").Call(level)

	var token windows.Token
	ok, _, err = api.NewProc("SaferComputeTokenFromLevel").Call(level, 0, uintptr(unsafe.Pointer(&token)), 0, 0)
	if ok == 0 {
		return err
	}
	defer token.Close()
	medium, err := windows.CreateWellKnownSid(windows.WinMediumLabelSid)
	if err != nil {
		return err
	}
	label := windows.Tokenmandatorylabel{Label: windows.SIDAndAttributes{Sid: medium, Attributes: windows.SE_GROUP_INTEGRITY}}
	if err := windows.SetTokenInformation(token, windows.TokenIntegrityLevel, (*byte)(unsafe.Pointer(&label)), label.Size()); err != nil {
		return err
	}
	admin, err := hasAdminRights(token)
	if err != nil {
		return err
	}
	if admin {
		return fmt.Errorf("无法移除管理员权限")
	}
	command := exec.Command(executable)
	command.SysProcAttr = &syscall.SysProcAttr{Token: syscall.Token(token)}
	if err := command.Start(); err != nil {
		return err
	}
	return command.Process.Release()
}
