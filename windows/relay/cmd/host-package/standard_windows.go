//go:build windows && hostpackage

package main

import (
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
	"unicode/utf16"
)

func launchStandard(root, executable string, configured bool) (string, error) {
	app, err := installPayload(root)
	if err != nil {
		return "", fmt.Errorf("无法准备被控端程序：%w", err)
	}
	source := filepath.Dir(executable)
	if err := installLauncher(app, executable); err != nil {
		return "", fmt.Errorf("无法准备权限升级入口：%w", err)
	}
	if configured {
		return "", startHost(app, source)
	}
	if err := configureIdentity(root, source, app); err != nil {
		return "", fmt.Errorf("无法准备本机配对：%w", err)
	}
	if err := startHost(app, ""); err != nil {
		return "", err
	}
	return exportPair(app, source, root)
}

func installLauncher(app, executable string) error {
	launcher := filepath.Join(app, "WindowsStream-Host.exe")
	if _, err := os.Stat(launcher); os.IsNotExist(err) {
		data, err := os.ReadFile(executable)
		if err != nil {
			return err
		}
		if err := writeAtomic(launcher, data); err != nil {
			return err
		}
	} else if err != nil {
		return err
	}
	ini := utf16.Encode([]rune("\uFEFF[package]\r\nlauncher=" + launcher + "\r\n"))
	encoded, err := binary.Append(nil, binary.LittleEndian, ini)
	if err != nil {
		return err
	}
	return writeAtomic(filepath.Join(app, "package.ini"), encoded)
}
