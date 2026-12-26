//go:build windows && hostpackage

package main

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"unsafe"

	"golang.org/x/sys/windows"
)

func launchAdministrator(pidText, creationText string) error {
	pid, err := strconv.ParseUint(pidText, 10, 32)
	if err != nil || pid == 0 {
		return errors.New("被控端权限交接参数无效")
	}
	expected, err := strconv.ParseUint(creationText, 10, 64)
	if err != nil || expected == 0 {
		return errors.New("被控端权限交接参数无效")
	}
	parent, err := windows.OpenProcess(windows.PROCESS_QUERY_LIMITED_INFORMATION|windows.SYNCHRONIZE, false, uint32(pid))
	if err != nil {
		return fmt.Errorf("无法找到原被控端：%w", err)
	}
	defer windows.CloseHandle(parent)
	source, owner, err := elevationSource(parent, uint32(pid), expected)
	if err != nil {
		return err
	}
	root, err := adminDirectory()
	if err != nil {
		return fmt.Errorf("无法准备管理员运行目录：%w", err)
	}
	root = filepath.Join(root, "configured-"+owner)
	if err := os.MkdirAll(root, 0700); err != nil {
		return err
	}
	app, err := installPayload(root)
	if err != nil {
		return fmt.Errorf("无法准备管理员权限被控端：%w", err)
	}
	for _, name := range []string{"host.ini", "relay.ini"} {
		target := filepath.Join(app, name)
		data, err := os.ReadFile(filepath.Join(source, name))
		if name == "relay.ini" && errors.Is(err, os.ErrNotExist) {
			if err := os.Remove(target); err != nil && !errors.Is(err, os.ErrNotExist) {
				return err
			}
			continue
		}
		if err != nil {
			return err
		}
		if name == "host.ini" {
			data = sanitizeAdminHostIni(data)
		}
		if err := writeAtomic(target, data); err != nil {
			return err
		}
	}
	return startHost(app, "", "-AdminRelay", "-UpgradeFromPid", pidText, "-UpgradeFromCreation", creationText,
		"-UpgradeFromFolder", source, "-UpgradeFromOwner", owner)
}

// 管理员权限交接时过滤普通用户可写目录带来的高危配置段（如 remote_files 白名单与外置路径），防止权限提升滥用。
func sanitizeAdminHostIni(raw []byte) []byte {
	text := strings.ReplaceAll(string(raw), "\r\n", "\n")
	lines := strings.Split(text, "\n")
	var out []string
	skipSection := false
	for _, line := range lines {
		trimmed := strings.TrimSpace(line)
		if strings.HasPrefix(trimmed, "[") && strings.HasSuffix(trimmed, "]") {
			sec := strings.ToLower(strings.TrimSpace(trimmed[1 : len(trimmed)-1]))
			skipSection = sec == "remote_files"
			if skipSection {
				continue
			}
		}
		if skipSection {
			continue
		}
		if eq := strings.IndexByte(trimmed, '='); eq > 0 {
			key := strings.ToLower(strings.TrimSpace(trimmed[:eq]))
			if key == "remote_files_ini" || key == "allow_loopback" {
				continue
			}
		}
		out = append(out, line)
	}
	return []byte(strings.Join(out, "\r\n"))
}

func elevationSource(parent windows.Handle, pid uint32, expected uint64) (string, string, error) {
	var created, exited, kernel, user windows.Filetime
	var session, parentSession uint32
	path := make([]uint16, 32768)
	length := uint32(len(path))
	if windows.GetProcessTimes(parent, &created, &exited, &kernel, &user) != nil ||
		uint64(created.HighDateTime)<<32|uint64(created.LowDateTime) != expected ||
		windows.ProcessIdToSessionId(pid, &parentSession) != nil ||
		windows.ProcessIdToSessionId(windows.GetCurrentProcessId(), &session) != nil || session != parentSession ||
		windows.QueryFullProcessImageName(parent, 0, &path[0], &length) != nil {
		return "", "", errors.New("原被控端已退出或登录会话已改变")
	}
	program := windows.UTF16ToString(path[:length])
	if !strings.EqualFold(filepath.Base(program), "WindowsStreamHost.exe") {
		return "", "", errors.New("原进程不是 WindowsStream 被控端")
	}
	var token windows.Token
	if err := windows.OpenProcessToken(parent, windows.TOKEN_QUERY, &token); err != nil {
		return "", "", err
	}
	defer token.Close()
	owner, err := token.GetTokenUser()
	if err != nil {
		return "", "", err
	}
	admin, err := hasAdminRights(token)
	if err != nil {
		return "", "", err
	}
	if admin {
		return "", "", errors.New("被控端已拥有管理员权限")
	}
	return filepath.Dir(program), owner.User.Sid.String(), nil
}

func adminDirectory() (string, error) {
	programFiles, err := windows.KnownFolderPath(windows.FOLDERID_ProgramFiles, 0)
	if err != nil {
		return "", err
	}
	root := filepath.Join(programFiles, "WindowsStreamRelayAdmin")
	descriptor, err := windows.SecurityDescriptorFromString("O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)")
	if err != nil {
		return "", err
	}
	attributes := windows.SecurityAttributes{
		Length:             uint32(unsafe.Sizeof(windows.SecurityAttributes{})),
		SecurityDescriptor: descriptor,
	}
	path := windows.StringToUTF16Ptr(root)
	err = windows.CreateDirectory(path, &attributes)
	if err != nil && !errors.Is(err, windows.ERROR_ALREADY_EXISTS) {
		return "", err
	}
	flags, err := windows.GetFileAttributes(path)
	if err != nil {
		return "", err
	}
	if flags&windows.FILE_ATTRIBUTE_REPARSE_POINT != 0 || flags&windows.FILE_ATTRIBUTE_DIRECTORY == 0 {
		return "", fmt.Errorf("管理员版安装目录无效")
	}
	acl, _, err := descriptor.DACL()
	if err != nil {
		return "", err
	}
	owner, _, err := descriptor.Owner()
	if err != nil {
		return "", err
	}
	err = windows.SetNamedSecurityInfo(root, windows.SE_FILE_OBJECT,
		windows.OWNER_SECURITY_INFORMATION|windows.DACL_SECURITY_INFORMATION|windows.PROTECTED_DACL_SECURITY_INFORMATION,
		owner, nil, acl, nil)
	return root, err
}
