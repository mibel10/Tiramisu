// tiramisu/src/trt/bridge_pipes.h
// In-process anonymous pipes, named pipes and mailslots (bridge_pipes.cpp).
//
// Scope, per core-nt-loader-audit-2026-12-22 fixes 2 and 9: everything that
// can live inside the one guest process is real (buffered byte/message
// queues, blocking + overlapped completion, IOCP/event/APC delivery).
// Cross-process peers do not exist in the AppContainer, so a named pipe or
// mailslot with no in-process server fails by name (ERROR_FILE_NOT_FOUND /
// ERROR_BAD_NETPATH) instead of fake-succeeding; Discord-RPC-style external
// pipes stay parked.
#ifndef TIRAMISU_BRIDGE_PIPES_H
#define TIRAMISU_BRIDGE_PIPES_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---- guest entry points (registered in the kernel32/kernelbase tables) ----
int TRT_STDCALL trt_CreatePipe(void** read_pipe, void** write_pipe,
                               void* sec_attrs, u32 size);
void* TRT_STDCALL trt_CreateNamedPipeW(const u16* name, u32 open_mode,
                                       u32 pipe_mode, u32 max_inst, u32 out_sz,
                                       u32 in_sz, u32 timeout, void* sec);
void* TRT_STDCALL trt_CreateNamedPipeA(const char* name, u32 open_mode,
                                       u32 pipe_mode, u32 max_inst, u32 out_sz,
                                       u32 in_sz, u32 timeout, void* sec);
int TRT_STDCALL trt_ConnectNamedPipe(void* pipe, void* overlapped);
int TRT_STDCALL trt_DisconnectNamedPipe(void* pipe);
int TRT_STDCALL trt_PeekNamedPipe(void* h, void* buf, u32 bytes, u32* read,
                                  u32* avail, u32* left);
int TRT_STDCALL trt_TransactNamedPipe(void* pipe, void* in_buf, u32 in_sz,
                                      void* out_buf, u32 out_sz, u32* read,
                                      void* overlapped);
int TRT_STDCALL trt_WaitNamedPipeW(const u16* name, u32 timeout);
int TRT_STDCALL trt_WaitNamedPipeA(const char* name, u32 timeout);
int TRT_STDCALL trt_CallNamedPipeW(const u16* pipe_name, void* in_buf,
                                   u32 in_size, void* out_buf, u32 out_size,
                                   u32* bytes_read, u32 timeout);
int TRT_STDCALL trt_CallNamedPipeA(const char* pipe_name, void* in_buf,
                                   u32 in_size, void* out_buf, u32 out_size,
                                   u32* bytes_read, u32 timeout);
int TRT_STDCALL trt_GetNamedPipeInfo(void* pipe, u32* flags, u32* out_size,
                                     u32* in_size, u32* max_inst);
int TRT_STDCALL trt_GetNamedPipeHandleStateW(void* h, u32* state, u32* inst,
                                             u32* max_cnt, u32* timeout,
                                             u16* user, u32 user_len);
int TRT_STDCALL trt_GetNamedPipeHandleStateA(void* h, u32* state, u32* inst,
                                             u32* max_cnt, u32* timeout,
                                             char* user, u32 user_len);
int TRT_STDCALL trt_SetNamedPipeHandleState(void* h, const u32* mode,
                                            const u32* max_cnt,
                                            const u32* timeout);
int TRT_STDCALL trt_GetNamedPipeClientProcessId(void* pipe, u32* pid);
int TRT_STDCALL trt_GetNamedPipeServerProcessId(void* pipe, u32* pid);
int TRT_STDCALL trt_GetNamedPipeClientSessionId(void* pipe, u32* session_id);
int TRT_STDCALL trt_GetNamedPipeServerSessionId(void* pipe, u32* session_id);
void* TRT_STDCALL trt_CreateMailslotW(const u16* name, u32 max_msg_size,
                                      u32 read_timeout, void* sec);
void* TRT_STDCALL trt_CreateMailslotA(const char* name, u32 max_msg_size,
                                      u32 read_timeout, void* sec);
int TRT_STDCALL trt_GetMailslotInfo(void* h, u32* max_msg_size, u32* next_size,
                                    u32* msg_count, u32* read_timeout);

// ---- integration hooks for bridge_kernel32 / gap / thread -----------------
// 1 when h is a live pipe/mailslot handle owned by this TU.
int trt_pipe_is_handle(void* h);
// CloseHandle dispatch: 1 handled, 0 not a pipe handle.
int trt_pipe_close(void* h);
// ReadFile/WriteFile (+Ex when apc_routine is set) dispatch:
// 1 handled (return value is the Win32 result), 0 not a pipe handle.
int trt_pipe_xfer(void* h, void* buf, u32 bytes, int is_write,
                  void* overlapped, void* apc_routine, int* result_out,
                  u32* n_out);
// CreateFileW intercept for \\.\pipe\... and \\.\mailslot\... names:
// 1 handled (*handle_out set, or INVALID_HANDLE_VALUE + last error),
// 0 not a pipe/mailslot name (caller continues into the VFS).
int trt_pipe_try_open_client(const u16* name, u32 access, u32 flags,
                             void** handle_out);
// CreateIoCompletionPort binding: 0 ok, ERROR_INVALID_HANDLE when not a pipe
// handle, ERROR_INVALID_PARAMETER when already bound.
u32 trt_pipe_bind_iocp(void* h, u64 port, u64 key);
// SetFileCompletionNotificationModes: 1 handled, 0 not a pipe handle.
int trt_pipe_set_completion_modes(void* h, u8 flags, int* result_out);
// CancelIo (overlapped==nullptr, this_thread_only=1) / CancelIoEx:
// 1 handled (result in *result_out), 0 not a pipe handle.
int trt_pipe_cancel_io(void* h, void* overlapped, int this_thread_only,
                       int* result_out);
// FlushFileBuffers: 1 handled, 0 not a pipe handle.
int trt_pipe_flush(void* h, int* result_out);
// DuplicateHandle: new handle value (same value, refcounted, like VFS files)
// or nullptr with last error set. Caller checks trt_pipe_is_handle first.
void* trt_pipe_dup(void* h, int inherit);
// Get/SetHandleInformation: 1 handled, 0 not a pipe handle.
int trt_pipe_get_handle_info(void* h, u32* flags_out);
int trt_pipe_set_handle_info(void* h, u32 mask, u32 flags);

#ifdef __cplusplus
}
#endif

#endif
