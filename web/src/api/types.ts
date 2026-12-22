export interface Envelope<T> {
  code: number;
  message: string;
  data: T;
}

export interface TokenResponse {
  token: string;
  expires_in: number;
  refresh_token?: string;
  refresh_expires_in?: number;
  device_session_id?: number;
  require_2fa?: boolean;
  temp_token?: string;
}

export interface Session {
  id: number;
  user_id: number;
  title: string;
  model: string;
  provider: string;
  created_at: string;
  updated_at: string;
}

export interface Message {
  id: number;
  session_id: number;
  role: 'user' | 'assistant';
  content: string;
  thinking_content?: string;
  tool_calls?: string;
  model?: string;
  created_at: string;
}

export interface DeviceSession {
  id: number;
  device_id: string;
  device_name: string;
  last_used_at: number;
  created_at: number;
}

export interface ChatStreamEvent {
  event?: string;
  data: string;
}
