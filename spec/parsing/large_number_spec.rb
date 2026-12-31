require 'spec_helper'
require 'open3'
require 'rbconfig'

describe 'Parsing very long text' do
  shared_examples 'running script successfully' do |script|
    it 'runs successfully' do
      # strtod there takes hours for that many digits.
      skip 'slow C library' if RUBY_PLATFORM.end_with?('mingw32') && script.include?('0.')
      _, err, status = Open3.capture3(RbConfig.ruby, "-I#{$LOAD_PATH.join(File::PATH_SEPARATOR)}", stdin_data: script)
      expect([err, status.exitstatus]).to eq(['', 0])
    end
  end

  context 'when parseing big floats' do
    include_examples('running script successfully', <<-EOS)
require "yajl"
Yajl::Parser.parse('[0.' + '1' * 2**23 + ']')
    EOS
  end

  context 'when parseing long hash key with symbolize_keys option' do
    include_examples('running script successfully', <<-EOS)
require "yajl"
Yajl::Parser.parse('{"' + 'a' * 2**23 + '": 0}', :symbolize_keys => true)
    EOS
  end
end
